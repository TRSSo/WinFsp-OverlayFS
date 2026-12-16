/* Ordinary Windows rename regression probes. */
static int TestLegacyUpperRename(PCWSTR Src, PCWSTR Dst, PCWSTR UpperSrc, PCWSTR Moved,
                                 BOOL Replace, BOOL Directory) {
  HANDLE Source = CreateFileW(Src, DELETE, OVL_SHARE, NULL, OPEN_EXISTING,
                              Directory ? FILE_FLAG_BACKUP_SEMANTICS : 0, NULL);
  if (Source == INVALID_HANDLE_VALUE)
    return 199;

  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (MoveFileExW(UpperSrc, Moved, 0)) {
    BOOL Created;
    if (Directory) {
      Created = CreateDirectoryW(UpperSrc, NULL);
    } else {
      HANDLE New = CreateFileW(UpperSrc, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
      DWORD Bytes;
      Created = New != INVALID_HANDLE_VALUE && WriteFile(New, "p", 1, &Bytes, NULL) && Bytes == 1;
      if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
    }
    if (Created) {
      Step = 2;
      R = RenameUpperHandle(Source, Dst, Replace);
      if (NT_SUCCESS(R))
        Step = 0;
    }
  }
  if (Step) fprintf(stderr, "Legacy upper rename: step=%d status=0x%08lX last=%lu\n",
                    Step, (ULONG)R, GetLastError());
  CloseHandle(Source);
  return Step ? 200 : 0;
}

static BOOL LegacyPathHasByte(PCWSTR Path, CHAR Expected) {
  HANDLE H = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  CHAR Byte;
  DWORD Count;
  BOOL Match = ReadFile(H, &Byte, 1, &Count, NULL) && Count == 1 && Byte == Expected;
  CloseHandle(H);
  return Match;
}

static int TestLegacyLowerRename(PCWSTR Src, PCWSTR Dst, PCWSTR UpperSrc, PCWSTR UpperDst,
                                  BOOL Replace) {
  HANDLE Source = CreateFileW(Src, DELETE | GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  HANDLE Blocker = INVALID_HANDLE_VALUE;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE || GetFileAttributesW(UpperSrc) != INVALID_FILE_ATTRIBUTES)
    goto End;

  HANDLE Foreign = CreateFileW(UpperSrc, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
  DWORD Count;
  BOOL Created = Foreign != INVALID_HANDLE_VALUE && WriteFile(Foreign, "p", 1, &Count, NULL) && Count == 1;
  if (Foreign != INVALID_HANDLE_VALUE) CloseHandle(Foreign);
  if (!Created)
    goto End;

  Step = 2;
  R = RenameUpperHandle(Source, Dst, Replace);
  if (NT_SUCCESS(R) || !LegacyPathHasByte(UpperSrc, 'p') ||
      (Replace ? !LegacyPathHasByte(UpperDst, 't') :
                 GetFileAttributesW(UpperDst) != INVALID_FILE_ATTRIBUTES))
    goto End;
  if (!DeleteFileW(UpperSrc))
    goto End;

  if (Replace) {
    /* Force the next attempt to fail only after publishing its own copy. */
    Step = 3;
    Blocker = CreateFileW(UpperDst, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          NULL, OPEN_EXISTING, 0, NULL);
    if (Blocker == INVALID_HANDLE_VALUE)
      goto End;
    R = RenameUpperHandle(Source, Dst, TRUE);
    if (NT_SUCCESS(R) || !LegacyPathHasByte(UpperSrc, 'l') || !LegacyPathHasByte(UpperDst, 't'))
      goto End;
    CloseHandle(Blocker);
    Blocker = INVALID_HANDLE_VALUE;
  }

  Step = 4;
  R = RenameUpperHandle(Source, Dst, Replace);
  if (NT_SUCCESS(R) && LegacyPathHasByte(UpperDst, 'l'))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Legacy lower rename: step=%d status=0x%08lX\n", Step, (ULONG)R);
  if (Blocker != INVALID_HANDLE_VALUE) CloseHandle(Blocker);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  return Step ? 202 : 0;
}

static int TestLegacyMergedDirRename(PCWSTR Src, PCWSTR Dst, PCWSTR UpperSrc,
                                     PCWSTR Moved, PCWSTR UpperDst) {
  HANDLE Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  PWSTR OriginalChild = StrCat2(Moved, L"\\upper-child");
  PWSTR CopiedChild = StrCat2(UpperSrc, L"\\lower-child");
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE || !OriginalChild || !CopiedChild ||
      !MoveFileExW(UpperSrc, Moved, 0) || !CreateDirectoryW(UpperSrc, NULL))
    goto End;

  Step = 2;
  R = RenameUpperHandle(Source, Dst, FALSE);
  if (NT_SUCCESS(R) || !LegacyPathHasByte(OriginalChild, 'u') ||
      GetFileAttributesW(CopiedChild) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(UpperDst) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 3;
  CloseHandle(Source);
  Source = INVALID_HANDLE_VALUE;
  if (!RemoveDirectoryW(UpperSrc) || !MoveFileExW(Moved, UpperSrc, 0))
    goto End;
  Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  if (Source == INVALID_HANDLE_VALUE)
    goto End;
  R = RenameUpperHandle(Source, Dst, FALSE);
  if (NT_SUCCESS(R))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Legacy merged directory rename: step=%d status=0x%08lX last=%lu\n",
                    Step, (ULONG)R, GetLastError());
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(CopiedChild);
  free(OriginalChild);
  return Step ? 203 : 0;
}

static int TestLegacyLowerDirectoryRename(PCWSTR Src, PCWSTR Dst, PCWSTR UpperSrc,
                                           PCWSTR UpperDst, PCWSTR LowerChild, BOOL Directory) {
  HANDLE Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  HANDLE Blocker = INVALID_HANDLE_VALUE;
  PWSTR Nested = StrCat2(UpperSrc, L"\\nested");
  PWSTR Child = Nested ? StrCat2(Nested, L"\\child") : NULL;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE || !Child ||
      GetFileAttributesW(UpperSrc) != INVALID_FILE_ATTRIBUTES)
    goto End;
  if (Directory) {
    if (!CreateDirectoryW(UpperSrc, NULL))
      goto End;
  } else {
    HANDLE H = CreateFileW(UpperSrc, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
    if (H == INVALID_HANDLE_VALUE)
      goto End;
    CloseHandle(H);
  }

  Step = 2;
  R = RenameUpperHandle(Source, Dst, FALSE);
  DWORD Attr = GetFileAttributesW(UpperSrc);
  if (NT_SUCCESS(R) || Attr == INVALID_FILE_ATTRIBUTES ||
      !!(Attr & FILE_ATTRIBUTE_DIRECTORY) != Directory ||
      GetFileAttributesW(UpperDst) != INVALID_FILE_ATTRIBUTES ||
      (Directory && GetFileAttributesW(Nested) != INVALID_FILE_ATTRIBUTES))
    goto End;
  if (!(Directory ? RemoveDirectoryW(UpperSrc) : DeleteFileW(UpperSrc)))
    goto End;

  Step = 3;
  Blocker = CreateFileW(LowerChild, GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, 0, NULL);
  if (Blocker == INVALID_HANDLE_VALUE)
    goto End;
  R = RenameUpperHandle(Source, Dst, FALSE);
  Attr = GetFileAttributesW(Nested);
  if (R != STATUS_SHARING_VIOLATION || Attr == INVALID_FILE_ATTRIBUTES ||
      !(Attr & FILE_ATTRIBUTE_DIRECTORY) ||
      GetFileAttributesW(Child) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(UpperDst) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 4;
  CloseHandle(Blocker);
  Blocker = INVALID_HANDLE_VALUE;
  R = RenameUpperHandle(Source, Dst, FALSE);
  if (NT_SUCCESS(R))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Legacy lower directory rename: step=%d status=0x%08lX last=%lu\n",
                    Step, (ULONG)R, GetLastError());
  if (Blocker != INVALID_HANDLE_VALUE) CloseHandle(Blocker);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(Child);
  free(Nested);
  return Step ? 204 : 0;
}

static int TestLegacyCaseRename(PCWSTR Src, PCWSTR Dst, PCWSTR Upper, PCWSTR Moved) {
  HANDLE Source = OpenUnderlying(Src, !Upper, DELETE | SYNCHRONIZE, 0);
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE)
    goto End;
  if (Upper) {
    if (!MoveFileExW(Upper, Moved, 0))
      goto End;
    HANDLE Foreign = CreateFileW(Upper, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
    DWORD Bytes;
    BOOL Wrote = Foreign != INVALID_HANDLE_VALUE && WriteFile(Foreign, "p", 1, &Bytes, NULL) && Bytes == 1;
    if (Foreign != INVALID_HANDLE_VALUE) CloseHandle(Foreign);
    if (!Wrote)
      goto End;

    Step = 2;
    R = RenameUpperHandle(Source, Dst, FALSE);
    if (NT_SUCCESS(R) || !LegacyPathHasByte(Upper, 'p') || !LegacyPathHasByte(Moved, 'a'))
      goto End;
    if (!DeleteFileW(Upper) || !MoveFileExW(Moved, Upper, 0))
      goto End;
  }

  Step = 3;
  R = RenameUpperHandle(Source, Dst, FALSE);
  if (NT_SUCCESS(R))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Legacy case-only rename: step=%d status=0x%08lX last=%lu\n",
                    Step, (ULONG)R, GetLastError());
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  return Step ? 208 : 0;
}
