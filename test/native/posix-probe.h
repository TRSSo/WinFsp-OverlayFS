/* Included by copy-up-probe.c to share its backing filesystem test hooks. */

typedef NTSTATUS (NTAPI *SET_FILE_INFORMATION)(HANDLE, PIO_STATUS_BLOCK, PVOID,
                                                ULONG, FILE_INFORMATION_CLASS);

static HANDLE OpenPosixProbeFile(PCWSTR Path, DWORD Access, DWORD Disposition) {
  return CreateFileW(Path, Access, OVL_SHARE, NULL, Disposition,
                     FILE_ATTRIBUTE_NORMAL, NULL);
}

static BOOL ReadPosixProbeByte(HANDLE H, CHAR Expected) {
  CHAR Byte;
  DWORD N;
  return H != INVALID_HANDLE_VALUE &&
         SetFilePointer(H, 0, NULL, FILE_BEGIN) == 0 &&
         ReadFile(H, &Byte, sizeof Byte, &N, NULL) && N == 1 && Byte == Expected;
}

static BOOL WritePosixProbeByte(HANDLE H, CHAR Byte) {
  DWORD N;
  return H != INVALID_HANDLE_VALUE &&
         WriteFile(H, &Byte, sizeof Byte, &N, NULL) && N == 1;
}

/* Exercise both extended operations, not just the volume capability bit. */
static int TestPosixBoundary(PCWSTR Dir, BOOL Supported) {
  static const WCHAR NewName[] = L"live";
  typedef struct {
    ULONG Flags;
    HANDLE RootDirectory;
    ULONG FileNameLength;
    WCHAR FileName[ARRAYSIZE(NewName)];
  } PROBE_RENAME;
  enum { DispositionEx = 64, RenameEx = 65 };
  SET_FILE_INFORMATION SetInfo = (SET_FILE_INFORMATION)GetProcAddress(
      GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile");
  PWSTR Live = StrCat2(Dir, L"\\live"), Incoming = StrCat2(Dir, L"\\incoming");
  HANDLE Old = INVALID_HANDLE_VALUE, Source = INVALID_HANDLE_VALUE;
  HANDLE Current = INVALID_HANDLE_VALUE, Replacement = INVALID_HANDLE_VALUE;
  NTSTATUS Rename = STATUS_UNSUCCESSFUL, Unlink = STATUS_UNSUCCESSFUL;
  ULONGLONG OldId = 0, SourceId = 0, OldAfter = 0, CurrentId = 0, ReplacementId = 0;
  int Result = 180;
  if (!SetInfo || !Live || !Incoming)
    goto End;
  Old = OpenPosixProbeFile(Live, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
  Source = OpenPosixProbeFile(Incoming, GENERIC_READ | GENERIC_WRITE | DELETE, CREATE_NEW);
  if (!WritePosixProbeByte(Old, 'a') || !WritePosixProbeByte(Source, 'b'))
    goto End;

  if (Supported && (!ProbeHandleId(Old, &OldId) ||
                    !ProbeHandleId(Source, &SourceId) || OldId == SourceId))
    goto End;

  PROBE_RENAME Info = {0};
  Info.Flags = 3; /* REPLACE_IF_EXISTS | POSIX_SEMANTICS */
  Info.FileNameLength = sizeof NewName - sizeof(WCHAR);
  memcpy(Info.FileName, NewName, Info.FileNameLength);
  IO_STATUS_BLOCK Io = {0};
  Rename = SetInfo(Source, &Io, &Info, FIELD_OFFSET(PROBE_RENAME, FileName) +
                   Info.FileNameLength, (FILE_INFORMATION_CLASS)RenameEx);

  ULONG Disposition = 3; /* DELETE | POSIX_SEMANTICS */
  if (!Supported) {
    Unlink = SetInfo(Source, &Io, &Disposition, sizeof Disposition,
                     (FILE_INFORMATION_CLASS)DispositionEx);
    Current = OpenPosixProbeFile(Live, GENERIC_READ, OPEN_EXISTING);
    Replacement = OpenPosixProbeFile(Incoming, GENERIC_READ, OPEN_EXISTING);
    if (Rename == STATUS_INVALID_PARAMETER && Unlink == STATUS_INVALID_PARAMETER &&
        ReadPosixProbeByte(Old, 'a') && ReadPosixProbeByte(Current, 'a') &&
        ReadPosixProbeByte(Replacement, 'b'))
      Result = 0;
    goto End;
  }

  if (!NT_SUCCESS(Rename) || !ReadPosixProbeByte(Old, 'a'))
    goto End;
  if (GetFileAttributesW(Incoming) != INVALID_FILE_ATTRIBUTES ||
      GetLastError() != ERROR_FILE_NOT_FOUND)
    goto End;
  Current = OpenPosixProbeFile(Live, GENERIC_READ, OPEN_EXISTING);
  if (!ReadPosixProbeByte(Current, 'b') || !ProbeHandleId(Old, &OldAfter) ||
      !ProbeHandleId(Current, &CurrentId) || OldAfter != OldId || CurrentId != SourceId)
    goto End;
  Unlink = SetInfo(Source, &Io, &Disposition, sizeof Disposition,
                   (FILE_INFORMATION_CLASS)DispositionEx);
  if (!NT_SUCCESS(Unlink))
    goto End;
  CloseHandle(Source);
  Source = INVALID_HANDLE_VALUE;
  if (GetFileAttributesW(Live) != INVALID_FILE_ATTRIBUTES ||
      GetLastError() != ERROR_FILE_NOT_FOUND || !ReadPosixProbeByte(Current, 'b'))
    goto End;
  Replacement = OpenPosixProbeFile(Live, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
  if (WritePosixProbeByte(Replacement, 'c') && ReadPosixProbeByte(Replacement, 'c') &&
      ReadPosixProbeByte(Current, 'b') && ReadPosixProbeByte(Old, 'a') &&
      ProbeHandleId(Replacement, &ReplacementId) &&
      ReplacementId != SourceId && ReplacementId != OldId)
    Result = 0;
  printf("POSIX replacement IDs: old=%llx source=%llx reopened=%llx recreated=%llx\n",
         OldId, SourceId, CurrentId, ReplacementId);

End:
  if (Replacement != INVALID_HANDLE_VALUE) CloseHandle(Replacement);
  if (Current != INVALID_HANDLE_VALUE) CloseHandle(Current);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  if (Result)
    fprintf(stderr, "POSIX boundary: supported=%d rename=0x%08lX unlink=0x%08lX last=%lu\n",
            Supported, (ULONG)Rename, (ULONG)Unlink, GetLastError());
  free(Incoming);
  free(Live);
  return Result;
}


static BOOL PosixPathIs(PCWSTR Path, CHAR Byte) {
  HANDLE H = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
  if (H == INVALID_HANDLE_VALUE)
    return !Byte && GetLastError() == ERROR_FILE_NOT_FOUND;
  BOOL Ok = Byte && ReadPosixProbeByte(H, Byte);
  CloseHandle(H);
  return Ok;
}

/* Test seam: commit the existing whiteout before detaching the upper
   name by handle. The public mount still rejects extended disposition. */
static NTSTATUS ProbePosixDetach(PCWSTR Rel, HANDLE Backing, BOOL *Attempted) {
  *Attempted = FALSE;
  HANDLE Marker;
  NTSTATUS R = PrepareWhiteout(Rel, &Marker);
  if (!NT_SUCCESS(R))
    return R;
  if (Backing != INVALID_HANDLE_VALUE) {
    ULONG Flags = 3; /* DELETE | POSIX_SEMANTICS */
    *Attempted = TRUE;
    if (!SetFileInformationByHandle(Backing, FileDispositionInfoEx, &Flags, sizeof Flags))
      R = W32Err(GetLastError());
  }
  return FinishWhiteout(Marker, R);
}

static int TestPosixWhiteout(PCWSTR Mount, BOOL Shadow) {
  PCWSTR Rel = Shadow ? L"\\posix-unlink-shadow" : L"\\posix-unlink-lower";
  PWSTR Visible = StrCat2(Mount, Rel), Upper = StrCat2(g_UpperRoot, Rel);
  PWSTR Lower = StrCat2(g_LowerRoot, Rel), Marker = WhiteoutPathOf(Rel);
  HANDLE Held = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  BOOL Attempted;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!Visible || !Upper || !Lower || !Marker)
    goto End;
  if (Shadow) {
    New = OpenPosixProbeFile(Upper, GENERIC_WRITE, CREATE_NEW);
    if (!WritePosixProbeByte(New, 'u'))
      goto End;
    CloseHandle(New);
    New = INVALID_HANDLE_VALUE;
  }
  CHAR Old = Shadow ? 'u' : 'l';
  Held = OpenPosixProbeFile(Shadow ? Upper : Lower, GENERIC_READ, OPEN_EXISTING);
  if (!ReadPosixProbeByte(Held, Old) || !PosixPathIs(Visible, Old))
    goto End;

  if (Shadow) {
    Step = 2;
    Del = OpenPosixProbeFile(Upper, DELETE, OPEN_EXISTING);
    if (Del == INVALID_HANDLE_VALUE)
      goto End;
    BlockedMarker = Marker;
    R = ProbePosixDetach(Rel, Del, &Attempted);
    BlockedMarker = NULL;
    if (NT_SUCCESS(R) || Attempted || !PosixPathIs(Visible, 'u'))
      goto End;
    Step = 3;
    /* An actual native failure: Held was opened without DELETE. */
    R = ProbePosixDetach(Rel, Held, &Attempted);
    if (NT_SUCCESS(R) || !Attempted || !PosixPathIs(Marker, 0) || !PosixPathIs(Visible, 'u'))
      goto End;
  }
  Step = 4;
  R = ProbePosixDetach(Rel, Del, &Attempted);
  if (!NT_SUCCESS(R) || Attempted != Shadow)
    goto End;
  if (Del != INVALID_HANDLE_VALUE) {
    CloseHandle(Del);
    Del = INVALID_HANDLE_VALUE;
  }
  Step = 5;
  if (!PosixPathIs(Visible, 0) || !ReadPosixProbeByte(Held, Old) || !PosixPathIs(Lower, 'l'))
    goto End;
  Step = 6;
  New = OpenPosixProbeFile(Visible, GENERIC_WRITE, CREATE_NEW);
  if (!WritePosixProbeByte(New, 'n'))
    goto End;
  CloseHandle(New);
  New = INVALID_HANDLE_VALUE;
  Step = 7;
  if (PosixPathIs(Visible, 'n') && ReadPosixProbeByte(Held, Old) &&
      DeleteFileW(Visible) && PosixPathIs(Visible, 0) && PosixPathIs(Lower, 'l'))
    Step = 0;

End:
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Held != INVALID_HANDLE_VALUE) CloseHandle(Held);
  if (Step)
    fprintf(stderr, "Whiteout unlink probe: shadow=%d step=%d status=0x%08lX\n",
            Shadow, Step, (ULONG)R);
  free(Visible); free(Upper); free(Lower); free(Marker);
  return Step ? 181 : 0;
}


static int TestPosixMountedUnlink(PCWSTR Path, BOOL LowerOnly) {
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  CHAR Original = LowerOnly ? 'l' : 'u';
  ULONG Disposition = 3; /* DELETE | POSIX_SEMANTICS */
  int Step = 1;
  Old = OpenPosixProbeFile(Path, LowerOnly ? GENERIC_READ : GENERIC_READ | GENERIC_WRITE,
                          OPEN_EXISTING);
  if (!ReadPosixProbeByte(Old, Original))
    goto End;
  Step = 2;
  DWORD Access = DELETE | GENERIC_READ | (LowerOnly ? 0 : GENERIC_WRITE);
  ULONG Keep = 0; /* DO_NOT_DELETE */
  Del = OpenPosixProbeFile(Path, Access, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Disposition, sizeof Disposition) ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Keep, sizeof Keep))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (!PosixPathIs(Path, Original) || !ReadPosixProbeByte(Old, Original))
    goto End;
  Del = OpenPosixProbeFile(Path, Access, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Disposition, sizeof Disposition))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  Step = 3;
  if (!PosixPathIs(Path, 0) || !ReadPosixProbeByte(Old, Original))
    goto End;
  Step = 4;
  New = OpenPosixProbeFile(Path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
  if (!WritePosixProbeByte(New, 'n') || !PosixPathIs(Path, 'n') ||
      !ReadPosixProbeByte(Old, Original))
    goto End;
  Step = 5;
  if (!LowerOnly && (SetFilePointer(Old, 0, NULL, FILE_BEGIN) != 0 ||
      !WritePosixProbeByte(Old, 'x') || !ReadPosixProbeByte(Old, 'x') ||
      !ReadPosixProbeByte(New, 'n')))
    goto End;
  /* Closing the last old handle must not affect the replacement. */
  CloseHandle(Old);
  Old = INVALID_HANDLE_VALUE;
  if (!ReadPosixProbeByte(New, 'n') || !PosixPathIs(Path, 'n'))
    goto End;
  Step = 0;

End:
  if (Step) fprintf(stderr, "Mounted POSIX unlink failed: %ls step=%d last=%lu\n",
                    Path, Step, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  return Step ? 182 : 0;
}


#include "posix-rename.h"

static int TestPosixMountedRename(PCWSTR Src, PCWSTR Dst, BOOL LowerTarget, BOOL LowerSource) {
  HANDLE Source = INVALID_HANDLE_VALUE, OldTarget = INVALID_HANDLE_VALUE;
  HANDLE OldSource = INVALID_HANDLE_VALUE, WriteTarget = INVALID_HANDLE_VALUE;
  DWORD ReadWrite = GENERIC_READ | GENERIC_WRITE;
  CHAR Before = LowerTarget ? 'l' : 't';
  CHAR SourceByte = LowerSource ? 's' : 'a';
  BOOL CheckIds = !LowerTarget && !LowerSource;
  ULONGLONG OldTargetId = 0, SourceId = 0;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  OldTarget = OpenPosixProbeFile(Dst, LowerTarget ? GENERIC_READ : ReadWrite, OPEN_EXISTING);
  if (LowerSource)
    OldSource = OpenPosixProbeFile(Src, GENERIC_READ, OPEN_EXISTING);
  /* No write access on a lower source: rename itself must perform copy-up. */
  Source = OpenPosixProbeFile(Src, (LowerSource ? GENERIC_READ : ReadWrite) | DELETE, OPEN_EXISTING);
  if (!ReadPosixProbeByte(OldTarget, Before) || !ReadPosixProbeByte(Source, SourceByte) ||
      (LowerSource && !ReadPosixProbeByte(OldSource, SourceByte)))
    goto End;
  if (CheckIds && (!ProbeHandleId(OldTarget, &OldTargetId) ||
                   !ProbeHandleId(Source, &SourceId) || OldTargetId == SourceId))
    goto End;

  Step = 2;
  if (!LowerSource && !LowerTarget) {
    if (MoveFileExW(Src, Dst, MOVEFILE_REPLACE_EXISTING))
      goto End;
    DWORD Error = GetLastError();
    if ((Error != ERROR_ACCESS_DENIED && Error != ERROR_SHARING_VIOLATION) ||
        !PosixPathIs(Src, SourceByte) || !PosixPathIs(Dst, Before))
      goto End;
  }
  R = ProbePosixReplacePath(Source, Src, Dst);
  if (!NT_SUCCESS(R) || !PosixPathIs(Src, 0) ||
      !PosixPathIs(Dst, SourceByte) || !ReadPosixProbeByte(OldTarget, Before))
    goto End;
  if (CheckIds) {
    HANDLE Current = OpenPosixProbeFile(Dst, GENERIC_READ, OPEN_EXISTING);
    ULONGLONG OldAfter = 0, CurrentId = 0;
    BOOL Match = ProbeHandleId(OldTarget, &OldAfter) && ProbeHandleId(Current, &CurrentId) &&
        OldAfter == OldTargetId && CurrentId == SourceId;
    if (Current != INVALID_HANDLE_VALUE)
      CloseHandle(Current);
    printf("Mounted POSIX replacement IDs: old=%llx source=%llx reopened=%llx\n",
           OldAfter, SourceId, CurrentId);
    if (!Match)
      goto End;
  }

  Step = 3;
  HANDLE Writer = Source;
  if (LowerSource)
    Writer = WriteTarget = OpenPosixProbeFile(Dst, ReadWrite, OPEN_EXISTING);
  if (Writer == INVALID_HANDLE_VALUE || SetFilePointer(Writer, 0, NULL, FILE_BEGIN) != 0 ||
      !WritePosixProbeByte(Writer, 'b') || !PosixPathIs(Dst, 'b') ||
      !ReadPosixProbeByte(Source, 'b') || !ReadPosixProbeByte(OldTarget, Before) ||
      (LowerSource && !ReadPosixProbeByte(OldSource, SourceByte)))
    goto End;
  if (!LowerTarget && (SetFilePointer(OldTarget, 0, NULL, FILE_BEGIN) != 0 ||
      !WritePosixProbeByte(OldTarget, 'x') || !ReadPosixProbeByte(OldTarget, 'x') ||
      !ReadPosixProbeByte(Source, 'b') || !PosixPathIs(Dst, 'b')))
    goto End;

  Step = 4;
  CloseHandle(OldTarget);
  OldTarget = INVALID_HANDLE_VALUE;
  CloseHandle(Source);
  Source = INVALID_HANDLE_VALUE;
  if (WriteTarget != INVALID_HANDLE_VALUE) {
    CloseHandle(WriteTarget);
    WriteTarget = INVALID_HANDLE_VALUE;
  }
  if (PosixPathIs(Dst, 'b') && DeleteFileW(Dst) &&
      PosixPathIs(Dst, 0) && PosixPathIs(Src, 0) &&
      (!LowerSource || ReadPosixProbeByte(OldSource, SourceByte)))
    Step = 0;

End:
  if (Step) fprintf(stderr, "Mounted POSIX replace failed: %ls lower source=%d step=%d status=0x%08lX last=%lu\n",
                    Dst, LowerSource, Step, (ULONG)R, GetLastError());
  if (WriteTarget != INVALID_HANDLE_VALUE) CloseHandle(WriteTarget);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  if (OldTarget != INVALID_HANDLE_VALUE) CloseHandle(OldTarget);
  if (OldSource != INVALID_HANDLE_VALUE) CloseHandle(OldSource);
  return Step ? 183 : 0;
}

static int RequirePosixVolume(PCWSTR Path) {
  DWORD Flags = 0;
  if (GetVolumeInformationW(Path, NULL, 0, NULL, NULL, &Flags, NULL, 0) &&
      (Flags & 0x400)) /* FILE_SUPPORTS_POSIX_UNLINK_RENAME */
    return 0;
  fprintf(stderr, "POSIX volume probe: %ls flags=0x%08lX last=%lu\n",
          Path, Flags, GetLastError());
  return 184;
}



static BOOL DirectorySeesReplacementChild(HANDLE Dir, BOOL Expected) {
  union {
    FILE_ID_BOTH_DIR_INFO Align;
    BYTE Bytes[1024];
  } Buffer;
  BOOL Seen = FALSE;
  for (UINT Batch = 0; Batch < 8; Batch++) {
    FILE_INFO_BY_HANDLE_CLASS Info = Batch ? FileIdBothDirectoryInfo : FileIdBothDirectoryRestartInfo;
    if (!GetFileInformationByHandleEx(Dir, Info, Buffer.Bytes, sizeof Buffer.Bytes)) {
      DWORD Error = GetLastError();
      return (Error == ERROR_NO_MORE_FILES || Error == ERROR_FILE_NOT_FOUND) && Seen == Expected;
    }
    for (DWORD Offset = 0;;) {
      FILE_ID_BOTH_DIR_INFO *Entry = (PVOID)(Buffer.Bytes + Offset);
      const WCHAR Name[] = L"replacement-only";
      if (Entry->FileNameLength == sizeof Name - sizeof(WCHAR) &&
          !wcsncmp(Entry->FileName, Name, ARRAYSIZE(Name) - 1))
        Seen = TRUE;
      if (!Entry->NextEntryOffset)
        break;
      if (Entry->NextEntryOffset > sizeof Buffer.Bytes - Offset -
                                 FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName))
        return FALSE;
      Offset += Entry->NextEntryOffset;
    }
  }
  return FALSE;
}

static int TestPosixDirectoryUnlink(PCWSTR Path, DWORD ExpectedError, BOOL VerifyEnumeration) {
  HANDLE Held = INVALID_HANDLE_VALUE, Delete = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  BY_HANDLE_FILE_INFORMATION Before, After, Replacement;
  ULONG Disposition = 3;
  DWORD Error = 0;
  int Step = 1;
  Held = CreateFileW(Path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, OVL_SHARE,
                     NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  Delete = CreateFileW(Path, DELETE, OVL_SHARE, NULL, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (Held == INVALID_HANDLE_VALUE || Delete == INVALID_HANDLE_VALUE ||
      !GetFileInformationByHandle(Held, &Before))
    goto End;
  Step = 2;
  if (!SetFileInformationByHandle(Delete, FileDispositionInfoEx, &Disposition, sizeof Disposition))
    Error = GetLastError();
  CloseHandle(Delete);
  Delete = INVALID_HANDLE_VALUE;
  if (Error != ExpectedError)
    goto End;
  if (ExpectedError) {
    DWORD Attr = GetFileAttributesW(Path);
    if (Attr != INVALID_FILE_ATTRIBUTES && (Attr & FILE_ATTRIBUTE_DIRECTORY))
      Step = 0;
    goto End;
  }

  Step = 3;
  if (GetFileAttributesW(Path) != INVALID_FILE_ATTRIBUTES ||
      GetLastError() != ERROR_FILE_NOT_FOUND || !CreateDirectoryW(Path, NULL))
    goto End;
  Step = 4;
  New = CreateFileW(Path, FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                    FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (New != INVALID_HANDLE_VALUE &&
      GetFileInformationByHandle(Held, &After) &&
      GetFileInformationByHandle(New, &Replacement) &&
      Before.nFileIndexHigh == After.nFileIndexHigh &&
      Before.nFileIndexLow == After.nFileIndexLow &&
      (Before.nFileIndexHigh != Replacement.nFileIndexHigh ||
       Before.nFileIndexLow != Replacement.nFileIndexLow))
    Step = 0;
  if (!Step && VerifyEnumeration) {
    Step = 5;
    PWSTR Child = StrCat2(Path, L"\\replacement-only");
    if (!Child)
      goto End;
    HANDLE H = OpenPosixProbeFile(Child, GENERIC_WRITE, CREATE_NEW);
    free(Child);
    if (H == INVALID_HANDLE_VALUE)
      goto End;
    CloseHandle(H);
    if (DirectorySeesReplacementChild(New, TRUE) &&
        DirectorySeesReplacementChild(Held, FALSE))
      Step = 0;
  }

End:
  if (Step) fprintf(stderr, "POSIX directory unlink: %ls step=%d wanted=%lu disposition=%lu last=%lu\n",
                    Path, Step, ExpectedError, Error, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Delete != INVALID_HANDLE_VALUE) CloseHandle(Delete);
  if (Held != INVALID_HANDLE_VALUE) CloseHandle(Held);
  return Step ? 185 : 0;
}


static HANDLE OpenPosixAds(PCWSTR Path, DWORD Access, DWORD Disposition) {
  return CreateFileW(Path, Access, OVL_SHARE, NULL, Disposition,
                     FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static BOOL AdsHasByte(PCWSTR Path, CHAR Byte) {
  HANDLE H = OpenPosixAds(Path, GENERIC_READ, OPEN_EXISTING);
  BOOL Ok = ReadPosixProbeByte(H, Byte);
  if (H != INVALID_HANDLE_VALUE)
    CloseHandle(H);
  return Ok;
}

static BOOL AdsHostIntact(PCWSTR Host, PCWSTR Sibling, BOOL Directory) {
  DWORD Attr = GetFileAttributesW(Host);
  return Attr != INVALID_FILE_ATTRIBUTES &&
         (Directory ? !!(Attr & FILE_ATTRIBUTE_DIRECTORY) : PosixPathIs(Host, 'h')) &&
         AdsHasByte(Sibling, 'k');
}

static int TestPosixAds(PCWSTR Host, BOOL Directory, BOOL Overlay) {
  PWSTR Path = StrCat2(Host, L":DeleteMe:$DATA"), Sibling = StrCat2(Host, L":KeepMe:$DATA");
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  ULONG Flags = 3; /* DELETE | POSIX_SEMANTICS */
  DWORD Error = 0, ReopenError = 0, Conflict = 0;
  const char *Result = "unclassified", *Reopened = "not-tested";
  int Step = 1;
  if (!Path || !Sibling)
    goto End;
  if (Directory) {
    if (!CreateDirectoryW(Host, NULL))
      goto End;
  } else {
    HANDLE H = OpenPosixProbeFile(Host, GENERIC_WRITE, CREATE_NEW);
    BOOL Ok = WritePosixProbeByte(H, 'h');
    if (H != INVALID_HANDLE_VALUE) CloseHandle(H);
    if (!Ok)
      goto End;
  }
  HANDLE H = OpenPosixAds(Sibling, GENERIC_WRITE, CREATE_NEW);
  BOOL Ok = WritePosixProbeByte(H, 'k');
  if (H != INVALID_HANDLE_VALUE) CloseHandle(H);
  if (!Ok)
    goto End;
  Old = OpenPosixAds(Path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
  Del = OpenPosixAds(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE || !WritePosixProbeByte(Old, 'a'))
    goto End;

  if (!Overlay) {
    /* Observe same-stream reopen without setting any disposition on the
       reopened handle: it may be unsupported or refer to the host instead. */
    H = ReOpenFile(Old, GENERIC_READ, OVL_SHARE, FILE_FLAG_BACKUP_SEMANTICS);
    if (H == INVALID_HANDLE_VALUE) {
      ReopenError = GetLastError();
      Reopened = "rejected";
    } else {
      Reopened = ReadPosixProbeByte(H, 'a') ? "same-stream" : "not-same-stream";
      CloseHandle(H);
    }
  }

  Step = 2;
  if (!SetFileInformationByHandle(Del, FileDispositionInfoEx, &Flags, sizeof Flags))
    Error = GetLastError();
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (!AdsHostIntact(Host, Sibling, Directory) || !ReadPosixProbeByte(Old, 'a'))
    goto End;
  if (Overlay || Error) {
    if (!Error || (Overlay && Error != ERROR_NOT_SUPPORTED) || !AdsHasByte(Path, 'a'))
      goto End;
    Result = "rejected";
  } else {
    Step = 3;
    New = OpenPosixAds(Path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
    if (New == INVALID_HANDLE_VALUE) {
      Conflict = GetLastError();
      CloseHandle(Old);
      Old = INVALID_HANDLE_VALUE;
      New = OpenPosixAds(Path, GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
      Result = "deferred";
    } else
      Result = "immediate";
    if (!WritePosixProbeByte(New, 'n') || !AdsHasByte(Path, 'n') ||
        (Old != INVALID_HANDLE_VALUE && !ReadPosixProbeByte(Old, 'a')))
      goto End;
  }
  if (Old != INVALID_HANDLE_VALUE) {
    CloseHandle(Old);
    Old = INVALID_HANDLE_VALUE;
  }
  if (New != INVALID_HANDLE_VALUE) {
    CloseHandle(New);
    New = INVALID_HANDLE_VALUE;
  }
  if (Overlay) {
    /* Legacy stream disposition must still work, with no base-file whiteout. */
    Step = 4;
    Del = OpenPosixAds(Path, DELETE, OPEN_EXISTING);
    FILE_DISPOSITION_INFO Legacy = {TRUE};
    if (Del == INVALID_HANDLE_VALUE ||
        !SetFileInformationByHandle(Del, FileDispositionInfo, &Legacy, sizeof Legacy))
      goto End;
    CloseHandle(Del);
    Del = INVALID_HANDLE_VALUE;
    H = OpenPosixAds(Path, GENERIC_READ, OPEN_EXISTING);
    if (H != INVALID_HANDLE_VALUE) {
      CloseHandle(H);
      goto End;
    }
    if (GetLastError() != ERROR_FILE_NOT_FOUND)
      goto End;
  }
  if (AdsHostIntact(Host, Sibling, Directory))
    Step = 0;

End:
  fprintf(Step ? stderr : stdout,
          "POSIX ADS %s %s: %s, disposition=%lu, create=%lu, reopen=%s:%lu, step=%d, path=%ls\n",
          Overlay ? "overlay" : "native", Directory ? "directory" : "file", Result,
          Error, Conflict, Reopened, ReopenError, Step, Host);
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  free(Path); free(Sibling);
  return Step ? 186 : 0;
}



static int TestPosixLinkUnlink(PCWSTR Path, BOOL Directory) {
  DWORD Options = FILE_FLAG_OPEN_REPARSE_POINT |
                  (Directory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  BYTE Before[MAXIMUM_REPARSE_DATA_BUFFER_SIZE], After[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
  DWORD B, A, Attr;
  ULONG Disposition = 3;
  int Step = 1;
  Old = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, Options, NULL);
  Del = CreateFileW(Path, DELETE, OVL_SHARE, NULL, OPEN_EXISTING, Options, NULL);
  if (Old == INVALID_HANDLE_VALUE || Del == INVALID_HANDLE_VALUE ||
      !DeviceIoControl(Old, FSCTL_GET_REPARSE_POINT, NULL, 0, Before, sizeof Before, &B, NULL))
    goto End;
  Step = 2;
  if (!SetFileInformationByHandle(Del, FileDispositionInfoEx, &Disposition, sizeof Disposition))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  Step = 3;
  if (GetFileAttributesW(Path) != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_FILE_NOT_FOUND)
    goto End;
  if (Directory) {
    if (!CreateDirectoryW(Path, NULL))
      goto End;
  } else {
    New = OpenPosixProbeFile(Path, GENERIC_WRITE, CREATE_NEW);
    if (!WritePosixProbeByte(New, 'n'))
      goto End;
    CloseHandle(New);
    New = INVALID_HANDLE_VALUE;
  }
  Step = 4;
  Attr = GetFileAttributesW(Path);
  if (Attr == INVALID_FILE_ATTRIBUTES || (Attr & FILE_ATTRIBUTE_REPARSE_POINT) ||
      !DeviceIoControl(Old, FSCTL_GET_REPARSE_POINT, NULL, 0, After, sizeof After, &A, NULL) ||
      A != B || memcmp(Before, After, B))
    goto End;
  CloseHandle(Old);
  Old = INVALID_HANDLE_VALUE;
  if ((Directory ? RemoveDirectoryW(Path) : DeleteFileW(Path)) &&
      GetFileAttributesW(Path) == INVALID_FILE_ATTRIBUTES &&
      GetLastError() == ERROR_FILE_NOT_FOUND)
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX reparse unlink: %ls step=%d last=%lu\n", Path, Step, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  return Step ? 187 : 0;
}



static int TestReadonlyRename(PCWSTR Dir, BOOL Live, BOOL LowerTarget) {
  PWSTR Src = StrCat2(Dir, L"\\source"), Dst = StrCat2(Dir, L"\\target");
  HANDLE Source = INVALID_HANDLE_VALUE, Old = INVALID_HANDLE_VALUE;
  const ULONG Flags = 1u | (Live ? 2u : 0);
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!Src || !Dst)
    goto End;
  Source = OpenPosixProbeFile(Src, GENERIC_READ | GENERIC_WRITE | DELETE, CREATE_NEW);
  if (!WritePosixProbeByte(Source, 'a'))
    goto End;
  if (!LowerTarget) {
    HANDLE H = OpenPosixProbeFile(Dst, GENERIC_WRITE, CREATE_NEW);
    BOOL Written = WritePosixProbeByte(H, 't');
    if (H != INVALID_HANDLE_VALUE)
      CloseHandle(H);
    if (!Written || !SetFileAttributesW(Dst, FILE_ATTRIBUTE_READONLY))
      goto End;
  }
  if (Live) {
    Old = OpenPosixProbeFile(Dst, GENERIC_READ, OPEN_EXISTING);
    if (!ReadPosixProbeByte(Old, 't'))
      goto End;
  }
  Step = 2;
  R = ProbeRenamePathEx(Source, Src, Dst, Flags);
  DWORD Attr = GetFileAttributesW(Dst);
  if ((R != STATUS_ACCESS_DENIED && R != STATUS_CANNOT_DELETE) ||
      !PosixPathIs(Src, 'a') || !PosixPathIs(Dst, 't') ||
      Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_READONLY))
    goto End;

  Step = 3;
  R = ProbeRenamePathEx(Source, Src, Dst, Flags | 0x40 /* IGNORE_READONLY_ATTRIBUTE */);
  Attr = GetFileAttributesW(Dst);
  if (!NT_SUCCESS(R) || !PosixPathIs(Src, 0) || !PosixPathIs(Dst, 'a') ||
      Attr == INVALID_FILE_ATTRIBUTES || (Attr & FILE_ATTRIBUTE_READONLY))
    goto End;

  Step = 4;
  if (Live) {
    BY_HANDLE_FILE_INFORMATION Info;
    if (!ReadPosixProbeByte(Old, 't') || !GetFileInformationByHandle(Old, &Info) ||
        !(Info.dwFileAttributes & FILE_ATTRIBUTE_READONLY))
      goto End;
  }
  Step = 0;

End:
  if (Step) fprintf(stderr, "Read-only replace %ls: step=%d flags=%02lX status=0x%08lX last=%lu\n",
                    Dir, Step, Flags, (ULONG)R, GetLastError());
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(Src); free(Dst);
  return Step ? 188 : 0;
}



static int TestPosixRenameRollback(PCWSTR Src, PCWSTR Dst, PCWSTR BackingDst, PCWSTR Marker,
                                  BOOL LowerSource) {
  HANDLE Source = INVALID_HANDLE_VALUE, OldTarget = INVALID_HANDLE_VALUE;
  HANDLE Blocker = INVALID_HANDLE_VALUE;
  PWSTR MarkerDir = StrDup(Marker);
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  CHAR Original = LowerSource ? 's' : 'u';
  int Step = 1;
  if (!MarkerDir || !wcsrchr(MarkerDir, L'\\'))
    goto End;
  *wcsrchr(MarkerDir, L'\\') = 0;
  if (GetFileAttributesW(MarkerDir) != INVALID_FILE_ATTRIBUTES)
    goto End;

  OldTarget = OpenPosixProbeFile(Dst, GENERIC_READ, OPEN_EXISTING);
  Source = OpenPosixProbeFile(Src, GENERIC_READ | DELETE, OPEN_EXISTING);
  /* WinFsp sees the mounted reader sharing delete. Only the backing
     volume sees this extra handle, which does not share delete. */
  Blocker = CreateFileW(BackingDst, GENERIC_READ | GENERIC_WRITE,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
  if (Blocker == INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Source, Original) ||
      !ReadPosixProbeByte(OldTarget, 't'))
    goto End;

  Step = 2;
  R = ProbePosixReplacePath(Source, Src, Dst);
  if ((R != STATUS_SHARING_VIOLATION && R != STATUS_ACCESS_DENIED && R != STATUS_CANNOT_DELETE) ||
      !PosixPathIs(Src, Original) || !PosixPathIs(Dst, 't') ||
      !ReadPosixProbeByte(Source, Original) || !ReadPosixProbeByte(OldTarget, 't'))
    goto End;
  Step = 3;
  /* The marker parent starts absent. Its creation proves that the request
     reached the overlay publication path, not just WinFsp's share checks. */
  DWORD Attr = GetFileAttributesW(MarkerDir);
  if (Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_DIRECTORY) ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetLastError() != ERROR_FILE_NOT_FOUND)
    goto End;

  Step = 4;
  CloseHandle(Blocker);
  Blocker = INVALID_HANDLE_VALUE;
  R = ProbePosixReplacePath(Source, Src, Dst);
  if (NT_SUCCESS(R) && PosixPathIs(Src, 0) && PosixPathIs(Dst, Original) &&
      ReadPosixProbeByte(Source, Original) && ReadPosixProbeByte(OldTarget, 't') &&
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX rename rollback: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (Blocker != INVALID_HANDLE_VALUE) CloseHandle(Blocker);
  if (OldTarget != INVALID_HANDLE_VALUE) CloseHandle(OldTarget);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(MarkerDir);
  return Step ? 189 : 0;
}




static DWORD DenyMarkerCreate(HANDLE Dir, PACL *Original, PSECURITY_DESCRIPTOR *Saved) {
  DWORD Error = GetSecurityInfo(Dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                NULL, NULL, Original, NULL, Saved);
  if (Error != ERROR_SUCCESS)
    return Error;
  HANDLE Token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &Token))
    return GetLastError();
  DWORD Size = 0;
  GetTokenInformation(Token, TokenUser, NULL, 0, &Size);
  PTOKEN_USER User = Size ? malloc(Size) : NULL;
  if (!User) {
    CloseHandle(Token);
    return ERROR_NOT_ENOUGH_MEMORY;
  }
  BOOL Ok = GetTokenInformation(Token, TokenUser, User, Size, &Size);
  Error = Ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(Token);
  if (Ok) {
    EXPLICIT_ACCESSW Deny = {0};
    Deny.grfAccessPermissions = FILE_ADD_FILE;
    Deny.grfAccessMode = DENY_ACCESS;
    Deny.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    Deny.Trustee.TrusteeType = TRUSTEE_IS_USER;
    Deny.Trustee.ptstrName = User->User.Sid;
    PACL Block = NULL;
    Error = SetEntriesInAclW(1, &Deny, *Original, &Block);
    if (Error == ERROR_SUCCESS)
      Error = SetSecurityInfo(Dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                              NULL, NULL, Block, NULL);
    if (Block)
      LocalFree(Block);
  }
  free(User);
  return Error;
}

static int TestWhiteoutPreflight(PCWSTR Path, PCWSTR Storage, BOOL LowerOnly, BOOL DeniedAcl) {
  PWSTR Marker = StrCat2(Storage, L"\\source");
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, Block = INVALID_HANDLE_VALUE;
  HANDLE AclHandle = INVALID_HANDLE_VALUE;
  PACL Original = NULL;
  PSECURITY_DESCRIPTOR Saved = NULL;
  BOOL ChangedAcl = FALSE;
  CHAR Expected = LowerOnly ? 'l' : 'u';
  ULONG Request = 3, Cancel = 0;
  DWORD Error = 0;
  int Step = 1;
  if (!Marker)
    goto End;
  Old = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
  Del = OpenPosixProbeFile(Path, GENERIC_READ | DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Old, Expected))
    goto End;

  if (DeniedAcl) {
    AclHandle = CreateFileW(Storage, READ_CONTROL | WRITE_DAC, OVL_SHARE, NULL,
                             OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (AclHandle == INVALID_HANDLE_VALUE)
      goto End;
    Error = DenyMarkerCreate(AclHandle, &Original, &Saved);
    if (Error != ERROR_SUCCESS)
      goto End;
    ChangedAcl = TRUE;
  } else {
    Block = OpenPosixProbeFile(Storage, GENERIC_WRITE, CREATE_NEW);
    if (!WritePosixProbeByte(Block, 'b'))
      goto End;
    CloseHandle(Block);
    Block = INVALID_HANDLE_VALUE;
  }
  Step = 2;
  if (SetFileInformationByHandle(Del, FileDispositionInfoEx, &Request, sizeof Request)) {
    /* Do not commit the bad disposition even when running against the old code. */
    SetFileInformationByHandle(Del, FileDispositionInfoEx, &Cancel, sizeof Cancel);
    goto End;
  }
  Error = GetLastError();
  if ((DeniedAcl ? Error != ERROR_ACCESS_DENIED :
         Error != ERROR_ALREADY_EXISTS && Error != ERROR_FILE_EXISTS && Error != ERROR_DIRECTORY) ||
      !ReadPosixProbeByte(Old, Expected))
    goto End;
  if (DeniedAcl) {
    if (PosixPathIs(Path, Expected))
      Step = 0;
    goto End;
  }

  Step = 3;
  /* Some backends reject path lookup through a corrupt marker parent.
     Verify both the open handle above and the name once storage is repaired. */
  if (!PosixPathIs(Storage, 'b') || !DeleteFileW(Storage) ||
      !PosixPathIs(Path, Expected) ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Request, sizeof Request) ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Cancel, sizeof Cancel))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (!PosixPathIs(Marker, 0) || !PosixPathIs(Path, Expected))
    goto End;
  Step = 4;
  Del = OpenPosixProbeFile(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Request, sizeof Request))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (PosixPathIs(Path, 0) && ReadPosixProbeByte(Old, Expected) &&
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (ChangedAcl &&
      SetSecurityInfo(AclHandle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                      NULL, NULL, Original, NULL) != ERROR_SUCCESS) {
    fprintf(stderr, "Could not restore test marker directory DACL\n");
    Step = 5;
  }
  if (Saved) LocalFree(Saved);
  if (AclHandle != INVALID_HANDLE_VALUE) CloseHandle(AclHandle);
  if (Step) fprintf(stderr, "POSIX whiteout preflight %ls: step=%d rejection=%lu last=%lu\n",
                    Path, Step, Error, GetLastError());
  if (Block != INVALID_HANDLE_VALUE) CloseHandle(Block);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  free(Marker);
  return Step ? 190 : 0;
}



static BOOL LegacyDeleteRefused(HANDLE H, BOOL Extended) {
  if (Extended) {
    ULONG Flags = 1; /* DELETE, no POSIX and no IGNORE_READONLY */
    if (SetFileInformationByHandle(H, FileDispositionInfoEx, &Flags, sizeof Flags)) {
      Flags = 0;
      SetFileInformationByHandle(H, FileDispositionInfoEx, &Flags, sizeof Flags);
      return FALSE;
    }
  } else {
    FILE_DISPOSITION_INFO Info = {TRUE};
    if (SetFileInformationByHandle(H, FileDispositionInfo, &Info, sizeof Info)) {
      Info.DeleteFile = FALSE;
      SetFileInformationByHandle(H, FileDispositionInfo, &Info, sizeof Info);
      return FALSE;
    }
  }
  return GetLastError() == ERROR_ACCESS_DENIED;
}

static int TestLegacyReadonlyDelete(PCWSTR Path, BOOL LowerOnly) {
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  ULONG Ignore = 0x11; /* DELETE | IGNORE_READONLY_ATTRIBUTE, still non-POSIX */
  CHAR Data = LowerOnly ? 'l' : 'r';
  int Step = 1;
  Old = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
  Del = OpenPosixProbeFile(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Old, Data))
    goto End;
  Step = 2;
  if (!LegacyDeleteRefused(Del, FALSE) || !LegacyDeleteRefused(Del, TRUE) ||
      !PosixPathIs(Path, Data) || !(GetFileAttributesW(Path) & FILE_ATTRIBUTE_READONLY))
    goto End;
  Step = 3;
  if (!SetFileInformationByHandle(Del, FileDispositionInfoEx, &Ignore, sizeof Ignore))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;

  Step = 4;
  /* The ignore flag grants permission to delete a read-only name. It
     must not give non-POSIX requests immediate name reuse. */
  New = OpenPosixProbeFile(Path, GENERIC_WRITE, CREATE_NEW);
  if (New != INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Old, Data))
    goto End;
  CloseHandle(Old);
  Old = INVALID_HANDLE_VALUE;
  Step = 5;
  for (UINT I = 0; I < 20; I++) {
    if (PosixPathIs(Path, 0)) {
      Step = 0;
      break;
    }
    Sleep(50);
  }

End:
  if (Step) fprintf(stderr, "Legacy read-only delete: %ls step=%d last=%lu\n", Path, Step, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Del != INVALID_HANDLE_VALUE) CloseHandle(Del);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  return Step ? 191 : 0;
}



static int TestLatePosixUnlinkFailure(PCWSTR Path, PCWSTR Backing, PCWSTR Storage, BOOL Metadata) {
  PWSTR Marker = StrCat2(Storage, L"\\source");
  HANDLE Old = INVALID_HANDLE_VALUE, Del = INVALID_HANDLE_VALUE;
  DWORD OriginalAttr = GetFileAttributesW(Backing);
  ULONG Flags = 3; /* DELETE | POSIX_SEMANTICS, do not ignore read-only */
  BOOL StorageBlocked = FALSE, BackingReadOnly = FALSE;
  int Step = 1;
  if (!Marker || OriginalAttr == INVALID_FILE_ATTRIBUTES)
    goto End;
  Old = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
  Del = OpenPosixProbeFile(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE || !ReadPosixProbeByte(Old, 'u') ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Flags, sizeof Flags))
    goto End;

  Step = 2;
  DWORD Attr = GetFileAttributesW(Storage);
  if (Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_DIRECTORY) ||
      !PosixPathIs(Marker, 0))
    goto End;

  Step = 3;
  /* Change the real backing after SetDelete has already succeeded. */
  if (Metadata) {
    if (!RemoveDirectoryW(Storage))
      goto End;
    HANDLE H = OpenPosixProbeFile(Storage, GENERIC_WRITE, CREATE_NEW);
    if (H == INVALID_HANDLE_VALUE)
      goto End;
    StorageBlocked = TRUE;
    BOOL Written = WritePosixProbeByte(H, 'b');
    CloseHandle(H);
    if (!Written)
      goto End;
  } else {
    if (!SetFileAttributesW(Backing, OriginalAttr | FILE_ATTRIBUTE_READONLY))
      goto End;
    BackingReadOnly = TRUE;
  }
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;

  Step = 4;
  if (!PosixPathIs(Backing, 'u') || !ReadPosixProbeByte(Old, 'u'))
    goto End;
  if (Metadata) {
    if (!PosixPathIs(Storage, 'b') || !DeleteFileW(Storage))
      goto End;
    StorageBlocked = FALSE;
  } else {
    DWORD AttrAfter = GetFileAttributesW(Backing);
    if (!PosixPathIs(Marker, 0) || AttrAfter == INVALID_FILE_ATTRIBUTES ||
        !(AttrAfter & FILE_ATTRIBUTE_READONLY) || !SetFileAttributesW(Backing, OriginalAttr))
      goto End;
    BackingReadOnly = FALSE;
  }

  Step = 5;
  if (!PosixPathIs(Path, 'u'))
    goto End;
  Del = OpenPosixProbeFile(Path, DELETE, OPEN_EXISTING);
  if (Del == INVALID_HANDLE_VALUE ||
      !SetFileInformationByHandle(Del, FileDispositionInfoEx, &Flags, sizeof Flags))
    goto End;
  CloseHandle(Del);
  Del = INVALID_HANDLE_VALUE;
  if (PosixPathIs(Path, 0) && ReadPosixProbeByte(Old, 'u') &&
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (Step) fprintf(stderr, "Late POSIX unlink: %ls metadata=%d step=%d last=%lu\n",
                    Path, Metadata, Step, GetLastError());
  if (Del != INVALID_HANDLE_VALUE) {
    ULONG Cancel = 0;
    SetFileInformationByHandle(Del, FileDispositionInfoEx, &Cancel, sizeof Cancel);
    CloseHandle(Del);
  }
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  if (StorageBlocked) DeleteFileW(Storage);
  if (BackingReadOnly) SetFileAttributesW(Backing, OriginalAttr);
  free(Marker);
  return Step ? 192 : 0;
}



static int TestPosixNoReplace(PCWSTR Src, PCWSTR Existing, PCWSTR Free, PCWSTR Marker, BOOL Lower) {
  HANDLE Source = INVALID_HANDLE_VALUE, Held = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  CHAR Original = Lower ? 's' : 'u';
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  Held = OpenPosixProbeFile(Src, GENERIC_READ, OPEN_EXISTING);
  Source = OpenPosixProbeFile(Src, GENERIC_READ | DELETE, OPEN_EXISTING);
  if (!ReadPosixProbeByte(Held, Original) || !ReadPosixProbeByte(Source, Original) ||
      !PosixPathIs(Existing, 'b') || GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto End;
  Step = 2;
  R = ProbeRenamePathEx(Source, Src, Existing, 2 /* POSIX without replace */);
  if (R != STATUS_OBJECT_NAME_COLLISION || !PosixPathIs(Src, Original) ||
      !PosixPathIs(Existing, 'b') || !ReadPosixProbeByte(Held, Original) ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 3;
  R = ProbeRenamePathEx(Source, Src, Free, 2);
  if (!NT_SUCCESS(R) || !PosixPathIs(Src, 0) || !PosixPathIs(Free, Original) ||
      !PosixPathIs(Existing, 'b') || GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 4;
  New = OpenPosixProbeFile(Free, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
  if (WritePosixProbeByte(New, 'n') && ReadPosixProbeByte(Source, 'n') &&
      ReadPosixProbeByte(Held, Lower ? Original : 'n') && PosixPathIs(Existing, 'b'))
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX no-replace: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  if (Held != INVALID_HANDLE_VALUE) CloseHandle(Held);
  return Step ? 193 : 0;
}


static int TestPosixRenameAnchor(PCWSTR Src, PCWSTR Dst, PCWSTR BackingSrc,
                                 PCWSTR Moved, PCWSTR BackingDst, PCWSTR WrongDst) {
  HANDLE Source = OpenPosixProbeFile(Src, GENERIC_READ | DELETE, OPEN_EXISTING);
  HANDLE Physical = INVALID_HANDLE_VALUE;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!ReadPosixProbeByte(Source, 'a'))
    goto End;
  Step = 2;
  Physical = OpenPosixProbeFile(BackingSrc, DELETE, OPEN_EXISTING);
  if (Physical == INVALID_HANDLE_VALUE)
    goto End;
  R = ProbeRenamePathEx(Physical, BackingSrc, Moved, 2);
  CloseHandle(Physical);
  if (!NT_SUCCESS(R) || !PosixPathIs(Moved, 'a'))
    goto End;

  Step = 3;
  Physical = OpenPosixProbeFile(BackingSrc, GENERIC_WRITE, CREATE_NEW);
  BOOL Created = WritePosixProbeByte(Physical, 'p');
  if (Physical != INVALID_HANDLE_VALUE) CloseHandle(Physical);
  if (!Created)
    goto End;

  Step = 4;
  R = ProbeRenamePathEx(Source, Src, Dst, 2);
  if (!NT_SUCCESS(R))
    goto End;
  Step = 5;
  if (PosixPathIs(BackingDst, 'a') && PosixPathIs(WrongDst, 0) &&
      PosixPathIs(Moved, 0) && PosixPathIs(BackingSrc, 'p') && ReadPosixProbeByte(Source, 'a'))
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX rename anchor: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  return Step ? 194 : 0;
}

static int TestPosixDirectoryRenameAnchor(PCWSTR Src, PCWSTR Dst, PCWSTR BackingSrc,
                                          PCWSTR Moved, PCWSTR BackingDst, PCWSTR WrongDst,
                                          BOOL Merged) {
  HANDLE Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  PWSTR Child = StrCat2(BackingDst, L"\\child");
  PWSTR ReplacementChild = StrCat2(BackingSrc, L"\\child");
  PWSTR MovedChild = Merged ? StrCat2(Moved, L"\\child") : NULL;
  PWSTR CopiedChild = Merged ? StrCat2(BackingSrc, L"\\lower-child") : NULL;
  if (Source == INVALID_HANDLE_VALUE || !Child || !ReplacementChild ||
      (Merged && (!MovedChild || !CopiedChild)))
    goto End;

  Step = 2;
  HANDLE Physical = OpenUnderlying(BackingSrc, TRUE, DELETE | SYNCHRONIZE, 0);
  if (Physical == INVALID_HANDLE_VALUE)
    goto End;
  R = ProbeRenamePathEx(Physical, BackingSrc, Moved, 2);
  CloseHandle(Physical);
  if (!NT_SUCCESS(R) || !CreateDirectoryW(BackingSrc, NULL))
    goto End;

  Step = 3;
  R = ProbeRenamePathEx(Source, Src, Dst, 2);
  if (Merged) {
    if (R != STATUS_FILE_DELETED || !PosixPathIs(MovedChild, 'a') ||
        !PosixPathIs(CopiedChild, 0) || GetFileAttributesW(BackingDst) != INVALID_FILE_ATTRIBUTES)
      goto End;

    Step = 4;
    CloseHandle(Source);
    Source = INVALID_HANDLE_VALUE;
    if (!RemoveDirectoryW(BackingSrc) || !MoveFileExW(Moved, BackingSrc, 0))
      goto End;
    Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
    if (Source == INVALID_HANDLE_VALUE)
      goto End;
    R = ProbeRenamePathEx(Source, Src, Dst, 2);
    if (NT_SUCCESS(R) && PosixPathIs(Child, 'a'))
      Step = 0;
    goto End;
  }
  if (!NT_SUCCESS(R))
    goto End;

  Step = 5;
  if (PosixPathIs(Child, 'a') && GetFileAttributesW(BackingSrc) != INVALID_FILE_ATTRIBUTES &&
      PosixPathIs(ReplacementChild, 0) && GetFileAttributesW(Moved) == INVALID_FILE_ATTRIBUTES &&
      GetFileAttributesW(WrongDst) == INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX directory rename anchor: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(Child);
  free(ReplacementChild);
  free(MovedChild);
  free(CopiedChild);
  return Step ? 195 : 0;
}

static int TestPosixLowerShadow(PCWSTR Src, PCWSTR Dst, PCWSTR BackingSrc, PCWSTR BackingDst,
                                BOOL SourceDir, BOOL ShadowDir, BOOL Replace) {
  HANDLE Source = OpenUnderlying(Src, SourceDir, DELETE | SYNCHRONIZE |
                                 (SourceDir ? 0 : GENERIC_READ), 0);
  ULONG Flags = Replace ? 3 : 2;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  PWSTR Replacement = ShadowDir ? StrCat2(BackingSrc, L"\\sentinel") : StrDup(BackingSrc);
  PWSTR CopiedChild = SourceDir && ShadowDir ? StrCat2(BackingSrc, L"\\lower-child") : NULL;
  if (Source == INVALID_HANDLE_VALUE || !Replacement || (SourceDir && ShadowDir && !CopiedChild) ||
      GetFileAttributesW(BackingSrc) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 2;
  if (ShadowDir && !CreateDirectoryW(BackingSrc, NULL))
    goto End;
  HANDLE New = OpenPosixProbeFile(Replacement, GENERIC_WRITE, CREATE_NEW);
  BOOL Wrote = WritePosixProbeByte(New, 'u');
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (!Wrote)
    goto End;

  Step = 3;
  R = ProbeRenamePathEx(Source, Src, Dst, Flags);
  if (R != STATUS_FILE_DELETED || !PosixPathIs(Replacement, 'u') ||
      (CopiedChild && !PosixPathIs(CopiedChild, 0)) ||
      !PosixPathIs(BackingDst, Replace ? 't' : 0))
    goto End;

  Step = 4;
  if (!DeleteFileW(Replacement) || (ShadowDir && !RemoveDirectoryW(BackingSrc)))
    goto End;
  R = ProbeRenamePathEx(Source, Src, Dst, Flags);
  if (NT_SUCCESS(R) && (SourceDir ? GetFileAttributesW(BackingDst) != INVALID_FILE_ATTRIBUTES :
                      PosixPathIs(BackingDst, 'l') && ReadPosixProbeByte(Source, 'l')))
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX lower shadow: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(CopiedChild);
  free(Replacement);
  return Step ? 196 : 0;
}

static int TestPosixLowerDirectoryRetry(PCWSTR Src, PCWSTR Dst, PCWSTR Storage,
                                        PCWSTR CopiedChild, PCWSTR BackingDst) {
  HANDLE Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  HANDLE Acl = INVALID_HANDLE_VALUE;
  PACL Original = NULL;
  PSECURITY_DESCRIPTOR Saved = NULL;
  BOOL Denied = FALSE;
  PWSTR Marker = StrCat2(Storage, L"\\source");
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE || !Marker ||
      GetFileAttributesW(CopiedChild) != INVALID_FILE_ATTRIBUTES ||
      !CreateDirectoryW(Storage, NULL))
    goto End;

  Acl = OpenUnderlying(Storage, TRUE, READ_CONTROL | WRITE_DAC | SYNCHRONIZE, 0);
  if (Acl == INVALID_HANDLE_VALUE || DenyMarkerCreate(Acl, &Original, &Saved) != ERROR_SUCCESS)
    goto End;
  Denied = TRUE;

  Step = 2;
  R = ProbeRenamePathEx(Source, Src, Dst, 2);
  /* The child existing in upper proves this failed after copy-up. */
  if (R != STATUS_ACCESS_DENIED || !PosixPathIs(CopiedChild, 'l') || !PosixPathIs(Marker, 0) ||
      GetFileAttributesW(BackingDst) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 3;
  if (SetSecurityInfo(Acl, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                      NULL, NULL, Original, NULL) != ERROR_SUCCESS)
    goto End;
  Denied = FALSE;
  R = ProbeRenamePathEx(Source, Src, Dst, 2);
  if (NT_SUCCESS(R) && GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (Denied)
    SetSecurityInfo(Acl, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, Original, NULL);
  if (Step) fprintf(stderr, "POSIX lower directory retry: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (Acl != INVALID_HANDLE_VALUE) CloseHandle(Acl);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  if (Saved) LocalFree(Saved);
  free(Marker);
  return Step ? 197 : 0;
}

static int TestPosixLowerDirectoryCopyRetry(PCWSTR Src, PCWSTR Dst, PCWSTR LowerFile,
                                            PCWSTR UpperNested, PCWSTR BackingDst, PCWSTR Marker) {
  HANDLE Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
  HANDLE Blocker = INVALID_HANDLE_VALUE;
  PWSTR UpperFile = StrCat2(UpperNested, L"\\blocked");
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (Source == INVALID_HANDLE_VALUE || !UpperFile ||
      GetFileAttributesW(UpperNested) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Blocker = CreateFileW(LowerFile, GENERIC_READ, FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (Blocker == INVALID_HANDLE_VALUE)
    goto End;

  Step = 2;
  R = ProbeRenamePathEx(Source, Src, Dst, 2);
  DWORD Attr = GetFileAttributesW(UpperNested);
  if (R != STATUS_SHARING_VIOLATION || Attr == INVALID_FILE_ATTRIBUTES ||
      !(Attr & FILE_ATTRIBUTE_DIRECTORY) || !PosixPathIs(UpperFile, 0) ||
      GetFileAttributesW(BackingDst) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto End;

  Step = 3;
  CloseHandle(Blocker);
  Blocker = INVALID_HANDLE_VALUE;
  R = ProbeRenamePathEx(Source, Src, Dst, 2);
  if (NT_SUCCESS(R) && GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    Step = 0;

End:
  if (Step) fprintf(stderr, "POSIX partial directory copy retry: %ls step=%d status=0x%08lX last=%lu\n",
                    Src, Step, (ULONG)R, GetLastError());
  if (Blocker != INVALID_HANDLE_VALUE) CloseHandle(Blocker);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(UpperFile);
  return Step ? 198 : 0;
}

static int TestMappedDirectoryRename(PCWSTR Src, PCWSTR Dst, BOOL ExpectLive, BOOL NativeClassic) {
  static const PCWSTR Suffix[] = {L":probe", L"\\nested\\child:probe"};
  HANDLE Source = INVALID_HANDLE_VALUE;
  HANDLE Files[ARRAYSIZE(Suffix)] = {0}, Maps[ARRAYSIZE(Suffix)] = {0};
  CHAR *Views[ARRAYSIZE(Suffix)] = {0};
  PWSTR Old[ARRAYSIZE(Suffix)] = {0}, New[ARRAYSIZE(Suffix)] = {0};
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!NativeClassic) {
    Source = OpenUnderlying(Src, TRUE, DELETE | SYNCHRONIZE, 0);
    if (Source == INVALID_HANDLE_VALUE)
      goto End;
  }
  for (SIZE_T I = 0; I < ARRAYSIZE(Suffix); ++I) {
    Old[I] = StrCat2(Src, Suffix[I]);
    New[I] = StrCat2(Dst, Suffix[I]);
    if (!Old[I] || !New[I])
      goto End;
    HANDLE H = OpenPosixAds(Old[I], GENERIC_READ | GENERIC_WRITE, CREATE_NEW);
    if (H == INVALID_HANDLE_VALUE)
      goto End;
    Files[I] = H;
    if (WritePosixProbeByte(H, (CHAR)('a' + I)))
      Maps[I] = CreateFileMappingW(H, NULL, PAGE_READWRITE, 0, 65536, NULL);
    if (!NativeClassic) {
      CloseHandle(H);
      Files[I] = NULL;
    }
    if (!Maps[I])
      goto End;
    Views[I] = MapViewOfFile(Maps[I], FILE_MAP_WRITE, 0, 0, 0);
    if (!Views[I] || *Views[I] != (CHAR)('a' + I))
      goto End;
  }

  Step = 2;
  if (NativeClassic) {
    BOOL Renamed = MoveFileExW(Src, Dst, 0);
    DWORD Error = Renamed ? ERROR_SUCCESS : GetLastError();
    printf("Native classic ADS directory rename with backing handles: error=%lu\n", Error);
    if (Renamed && !MoveFileExW(Dst, Src, 0))
      goto End;
    for (SIZE_T I = 0; I < ARRAYSIZE(Suffix); ++I) {
      CloseHandle(Files[I]);
      Files[I] = NULL;
    }
    /* Same directory, same mappings: only the backing handles changed. */
    if (!MoveFileExW(Src, Dst, 0))
      goto End;
    printf("Native classic ADS directory rename with only mappings: success\n");
  } else {
    R = ProbeRenamePathEx(Source, Src, Dst, 2);
    if (ExpectLive ? !NT_SUCCESS(R) :
        (R != STATUS_ACCESS_DENIED && R != STATUS_SHARING_VIOLATION && R != STATUS_CANNOT_DELETE))
      goto End;
    if (!ExpectLive && (GetFileAttributesW(Src) == INVALID_FILE_ATTRIBUTES ||
                        GetFileAttributesW(Dst) != INVALID_FILE_ATTRIBUTES))
      goto End;
  }

  Step = 3;
  for (SIZE_T I = 0; I < ARRAYSIZE(Suffix); ++I) {
    /* The app closed its ADS file handle before the rename attempt. This
       write still has to reach the opened backing stream through paging I/O. */
    *Views[I] = (CHAR)('x' + I);
    if (!FlushViewOfFile(Views[I], 1) || !UnmapViewOfFile(Views[I]))
      goto End;
    Views[I] = NULL;
    CloseHandle(Maps[I]);
    Maps[I] = NULL;
  }
  if (!NativeClassic && !ExpectLive) {
    R = ProbeRenamePathEx(Source, Src, Dst, 2);
    if (!NT_SUCCESS(R))
      goto End;
  }

  Step = 4;
  if (GetFileAttributesW(Src) != INVALID_FILE_ATTRIBUTES)
    goto End;
  for (SIZE_T I = 0; I < ARRAYSIZE(Suffix); ++I)
    if (!AdsHasByte(New[I], (CHAR)('x' + I)))
      goto End;
  Step = 0;

End:
  if (Step) fprintf(stderr, "Mapped ADS directory rename: classic=%u live=%u step=%d status=0x%08lX last=%lu\n",
                    (unsigned)NativeClassic, (unsigned)ExpectLive, Step, (ULONG)R, GetLastError());
  for (SIZE_T I = 0; I < ARRAYSIZE(Suffix); ++I) {
    if (Views[I]) UnmapViewOfFile(Views[I]);
    if (Maps[I]) CloseHandle(Maps[I]);
    if (Files[I]) CloseHandle(Files[I]);
    free(Old[I]);
    free(New[I]);
  }
  if (Source != INVALID_HANDLE_VALUE)
    CloseHandle(Source);
  return Step ? 209 : 0;
}

static int RunPosixProbe(int argc, wchar_t **argv) {
  if (argc == 5 && !wcscmp(argv[1], L"--posix-mapped-ads-rename"))
    return TestMappedDirectoryRename(argv[2], argv[3], !wcscmp(argv[4], L"live"), FALSE);
  if (argc == 4 && !wcscmp(argv[1], L"--native-mapped-ads-rename"))
    return TestMappedDirectoryRename(argv[2], argv[3], TRUE, TRUE);
  if (argc == 8 && !wcscmp(argv[1], L"--posix-lower-dir-copy-retry"))
    return TestPosixLowerDirectoryCopyRetry(argv[2], argv[3], argv[4], argv[5], argv[6], argv[7]);
  if (argc == 7 && !wcscmp(argv[1], L"--posix-lower-dir-retry"))
    return TestPosixLowerDirectoryRetry(argv[2], argv[3], argv[4], argv[5], argv[6]);
  if (argc == 9 && !wcscmp(argv[1], L"--posix-lower-shadow"))
    return TestPosixLowerShadow(argv[2], argv[3], argv[4], argv[5],
                                !wcscmp(argv[6], L"directory"), !wcscmp(argv[7], L"directory"),
                                !wcscmp(argv[8], L"replace"));
  if (argc == 9 && !wcscmp(argv[1], L"--posix-directory-rename-anchor"))
    return TestPosixDirectoryRenameAnchor(argv[2], argv[3], argv[4], argv[5], argv[6], argv[7],
                                          !wcscmp(argv[8], L"merged"));
  if (argc == 8 && !wcscmp(argv[1], L"--posix-rename-anchor"))
    return TestPosixRenameAnchor(argv[2], argv[3], argv[4], argv[5], argv[6], argv[7]);
  if (argc == 7 && !wcscmp(argv[1], L"--posix-no-replace"))
    return TestPosixNoReplace(argv[3], argv[4], argv[5], argv[6], !wcscmp(argv[2], L"lower"));
  if (argc == 6 && !wcscmp(argv[1], L"--late-posix-unlink"))
    return TestLatePosixUnlinkFailure(argv[3], argv[4], argv[5], !wcscmp(argv[2], L"marker"));
  if (argc == 4 && !wcscmp(argv[1], L"--legacy-readonly-delete"))
    return TestLegacyReadonlyDelete(argv[3], !wcscmp(argv[2], L"lower"));
  if (argc == 6 && !wcscmp(argv[1], L"--whiteout-preflight"))
    return TestWhiteoutPreflight(argv[4], argv[5], !wcscmp(argv[2], L"lower"),
                                  !wcscmp(argv[3], L"acl"));
  if (argc == 7 && !wcscmp(argv[1], L"--posix-rename-rollback"))
    return TestPosixRenameRollback(argv[3], argv[4], argv[5], argv[6],
                                   !wcscmp(argv[2], L"lower"));
  if (argc == 5 && !wcscmp(argv[1], L"--readonly-rename"))
    return TestReadonlyRename(argv[4], !wcscmp(argv[2], L"live"), !wcscmp(argv[3], L"lower"));
  if (argc == 4 && !wcscmp(argv[1], L"--posix-link"))
    return TestPosixLinkUnlink(argv[3], !wcscmp(argv[2], L"dir"));
  if (argc == 5 && !wcscmp(argv[1], L"--posix-ads"))
    return TestPosixAds(argv[4], !wcscmp(argv[3], L"directory"), !wcscmp(argv[2], L"overlay"));
  if ((argc == 4 || argc == 5) && !wcscmp(argv[1], L"--posix-directory"))
    return TestPosixDirectoryUnlink(argv[2], wcstoul(argv[3], NULL, 10), argc == 5);
  if (argc == 4 && !wcscmp(argv[1], L"--require-posix-volume"))
    return RequirePosixVolume(argv[2]) || RequirePosixVolume(argv[3]) ? 184 : 0;
  if (argc == 6 && !wcscmp(argv[1], L"--posix-mounted-rename"))
    return TestPosixMountedRename(argv[4], argv[5], !wcscmp(argv[2], L"lower"),
                                  !wcscmp(argv[3], L"lower"));
  if (argc == 4 && !wcscmp(argv[1], L"--posix-mounted-unlink"))
    return TestPosixMountedUnlink(argv[3], !wcscmp(argv[2], L"lower"));
  if (argc == 4 && !wcscmp(argv[1], L"--posix-boundary"))
    return TestPosixBoundary(argv[3], !wcscmp(argv[2], L"native"));
  return -1; /* Not a POSIX command. */
}

static int RunPosixWhiteoutProbe(PCWSTR Mount) {
  InitializeCriticalSection(&g_CopyUpCs);
  int Result = TestPosixWhiteout(Mount, TRUE);
  if (!Result)
    Result = TestPosixWhiteout(Mount, FALSE);
  DeleteCriticalSection(&g_CopyUpCs);
  return Result;
}
