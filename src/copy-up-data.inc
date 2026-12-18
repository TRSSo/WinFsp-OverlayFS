typedef struct {
  PVOID Data;
  DWORD Capacity;
} COPY_BUFFER;

/* No live bytes when growing. Continue with the smaller buffer on OOM. */
static void GrowCopyBuffer(COPY_BUFFER *Buffer) {
  if (Buffer->Capacity == COPY_BUF_SIZE)
    return;
  PVOID Data = malloc(COPY_BUF_SIZE);
  if (Data) {
    free(Buffer->Data);
    Buffer->Data = Data;
    Buffer->Capacity = COPY_BUF_SIZE;
  }
}

/* A negative length copies to EOF; a range must supply every requested byte. */
static NTSTATUS CopyBytes(HANDLE Src, HANDLE Dst, COPY_BUFFER *Buffer, LONGLONG Length) {
  DWORD BeforeGrowth = Length < 0 && Buffer->Capacity < COPY_BUF_SIZE ? Buffer->Capacity : 0;
  while (Length) {
    DWORD Wanted = Length > 0 && Length < Buffer->Capacity ? (DWORD)Length : Buffer->Capacity;
    DWORD Got;
    if (!ReadFile(Src, Buffer->Data, Wanted, &Got, NULL))
      return W32Err(GetLastError());
    if (!Got)
      return Length < 0 ? STATUS_SUCCESS : STATUS_END_OF_FILE;
    if (Length > 0)
      Length -= Got;
    BOOL Grow = BeforeGrowth && Got >= BeforeGrowth;
    if (BeforeGrowth)
      BeforeGrowth = Grow ? 0 : BeforeGrowth - Got;
    PUINT8 Next = Buffer->Data;
    while (Got) {
      DWORD Written;
      if (!WriteFile(Dst, Next, Got, &Written, NULL))
        return W32Err(GetLastError());
      if (!Written || Written > Got)
        return STATUS_UNEXPECTED_IO_ERROR;
      Got -= Written;
      Next += Written;
    }
    if (Grow)
      GrowCopyBuffer(Buffer);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS CopyStreamBytes(HANDLE Src, HANDLE Dst, COPY_BUFFER *Buffer) {
  return CopyBytes(Src, Dst, Buffer, -1);
}

static BOOL SparseControlUnsupported(DWORD Error) {
  return Error == ERROR_INVALID_FUNCTION || Error == ERROR_NOT_SUPPORTED;
}

/* This runs only for an existing sparse data stream. If either backing
   filesystem lacks sparse support, preserve the data through the dense path. */
static NTSTATUS CopySparseBytes(HANDLE Src, HANDLE Dst, COPY_BUFFER *Buffer) {
  LARGE_INTEGER Size;
  if (!GetFileSizeEx(Src, &Size))
    return W32Err(GetLastError());

  GrowCopyBuffer(Buffer);
  FILE_ALLOCATED_RANGE_BUFFER Ranges[64];
  LONGLONG Cursor = 0;
  BOOL Sparse = FALSE;
  do {
    FILE_ALLOCATED_RANGE_BUFFER Query;
    Query.FileOffset.QuadPart = Cursor;
    Query.Length.QuadPart = Size.QuadPart - Cursor;
    DWORD Bytes = 0;
    DWORD Error = ERROR_SUCCESS;
    if (Query.Length.QuadPart &&
        !DeviceIoControl(Src, FSCTL_QUERY_ALLOCATED_RANGES, &Query, sizeof Query,
                         Ranges, sizeof Ranges, &Bytes, NULL))
      Error = GetLastError();
    if (Error != ERROR_SUCCESS && Error != ERROR_MORE_DATA)
      return !Sparse && SparseControlUnsupported(Error) ?
             CopyStreamBytes(Src, Dst, Buffer) : W32Err(Error);
    if (Bytes > sizeof Ranges || Bytes % sizeof Ranges[0] ||
        (Error == ERROR_MORE_DATA && !Bytes))
      return STATUS_UNEXPECTED_IO_ERROR;

    if (!Sparse) {
      DWORD Ignored;
      if (!DeviceIoControl(Dst, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &Ignored, NULL)) {
        DWORD SetError = GetLastError();
        return SparseControlUnsupported(SetError) ?
               CopyStreamBytes(Src, Dst, Buffer) : W32Err(SetError);
      }
      Sparse = TRUE;
    }
    for (DWORD I = 0; I < Bytes / sizeof Ranges[0]; ++I) {
      LARGE_INTEGER Start = Ranges[I].FileOffset;
      LONGLONG Length = Ranges[I].Length.QuadPart;
      if (Start.QuadPart < Cursor || Start.QuadPart >= Size.QuadPart || Length <= 0)
        return STATUS_UNEXPECTED_IO_ERROR;
      if (Length > Size.QuadPart - Start.QuadPart)
        Length = Size.QuadPart - Start.QuadPart;
      if (!SetFilePointerEx(Src, Start, NULL, FILE_BEGIN) ||
          !SetFilePointerEx(Dst, Start, NULL, FILE_BEGIN))
        return W32Err(GetLastError());
      NTSTATUS R = CopyBytes(Src, Dst, Buffer, Length);
      if (!NT_SUCCESS(R))
        return R;
      Cursor = Start.QuadPart + Length;
    }
    if (Error != ERROR_MORE_DATA)
      break;
  } while (Cursor < Size.QuadPart);

  FILE_END_OF_FILE_INFO Eof = {Size};
  return SetFileInformationByHandle(Dst, FileEndOfFileInfo, &Eof, sizeof Eof) ?
         STATUS_SUCCESS : W32Err(GetLastError());
}

/* Only copy a native named $DATA stream of the still-open source object. */
static NTSTATUS CopyNamedStream(PCWSTR Src, PCWSTR Stage, PCWSTR Stream,
                                const BY_HANDLE_FILE_INFORMATION *Source, COPY_BUFFER *Buffer, BOOLEAN Link) {
  PCWSTR Suffix = Stream[0] == L':' ? wcschr(Stream + 1, L':') : NULL;
  if (!Suffix || Suffix == Stream + 1 || _wcsicmp(Suffix, L":$DATA"))
    return STATUS_IO_DEVICE_ERROR;
  for (PCWSTR P = Stream + 1; P < Suffix; ++P)
    if (*P == L'\\' || *P == L'/')
      return STATUS_IO_DEVICE_ERROR;

  PWSTR From = StrCat2(Src, Stream);
  PWSTR To = StrCat2(Stage, Stream);
  if (!From || !To) {
    free(From);
    free(To);
    return STATUS_NO_MEMORY;
  }

  HANDLE In = CreateFileW(From, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN |
                           (Link ? FILE_FLAG_BACKUP_SEMANTICS : 0), NULL);
  NTSTATUS R = In == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : STATUS_SUCCESS;
  if (NT_SUCCESS(R)) {
    BY_HANDLE_FILE_INFORMATION Info;
    if (!GetFileInformationByHandle(In, &Info))
      R = W32Err(GetLastError());
    else if (Info.dwVolumeSerialNumber != Source->dwVolumeSerialNumber ||
             Info.nFileIndexHigh != Source->nFileIndexHigh ||
             Info.nFileIndexLow != Source->nFileIndexLow ||
             (!Link && (Info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)))
      R = STATUS_SHARING_VIOLATION;
    if (NT_SUCCESS(R)) {
      HANDLE Out = CreateFileW(To, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                               Link ? (FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS)
                                    : FILE_ATTRIBUTE_NORMAL, NULL);
      if (Out == INVALID_HANDLE_VALUE)
        R = W32Err(GetLastError());
      else {
        R = Info.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE ?
            CopySparseBytes(In, Out, Buffer) : CopyStreamBytes(In, Out, Buffer);
        CloseHandle(Out);
      }
    }
    CloseHandle(In);
  }
  free(From);
  free(To);
  return R;
}

/* Query the stream inventory on the same opened backing object. */
static NTSTATUS QueryBackingStreams(HANDLE Handle, PVOID *PList, PDWORD PCapacity) {
  *PList = NULL;
  *PCapacity = 0;
  PVOID List = NULL;
  for (DWORD Capacity = 4096;; Capacity *= 2) {
    PVOID NewList = realloc(List, Capacity);
    if (!NewList) {
      free(List);
      return STATUS_NO_MEMORY;
    }
    List = NewList;
    memset(List, 0, sizeof(FILE_STREAM_INFO));
    if (GetFileInformationByHandleEx(Handle, FileStreamInfo, List, Capacity)) {
      const FILE_STREAM_INFO *First = List;
      if (!First->StreamNameLength && !First->NextEntryOffset) {
        free(List);
        return STATUS_SUCCESS;
      }
      *PList = List;
      *PCapacity = Capacity;
      return STATUS_SUCCESS;
    }
    DWORD Error = GetLastError();
    if (Error == ERROR_HANDLE_EOF || Error == ERROR_NO_MORE_FILES) {
      free(List);
      return STATUS_SUCCESS;
    }
    if ((Error != ERROR_MORE_DATA && Error != ERROR_INSUFFICIENT_BUFFER) || Capacity > MAXDWORD / 2) {
      free(List);
      return W32Err(Error);
    }
  }
}

static NTSTATUS CopyStreamList(HANDLE SourceHandle, PCWSTR Src, PCWSTR Stage,
                              COPY_BUFFER *Buffer, const void *List, DWORD Capacity, BOOLEAN Link) {
  NTSTATUS R = STATUS_SUCCESS;
  BY_HANDLE_FILE_INFORMATION Source;
  BOOLEAN HaveIdentity = FALSE;
  const DWORD Header = FIELD_OFFSET(FILE_STREAM_INFO, StreamName);
  for (DWORD Offset = 0; NT_SUCCESS(R);) {
    if (Capacity - Offset < Header) {
      R = STATUS_IO_DEVICE_ERROR;
      break;
    }
    const FILE_STREAM_INFO *Info = (const void *)((const BYTE *)List + Offset);
    DWORD EntrySize = Info->NextEntryOffset ? Info->NextEntryOffset : Capacity - Offset;
    DWORD NameSize = Info->StreamNameLength;
    if (EntrySize < Header || EntrySize > Capacity - Offset || !NameSize ||
        NameSize > EntrySize - Header || NameSize % sizeof(WCHAR) ||
        (Info->NextEntryOffset && EntrySize % sizeof(DWORD))) {
      R = STATUS_IO_DEVICE_ERROR;
      break;
    }
    SIZE_T Characters = NameSize / sizeof(WCHAR);
    if (Characters != ARRAYSIZE(L"::$DATA") - 1 ||
        _wcsnicmp(Info->StreamName, L"::$DATA", Characters)) {
      if (!HaveIdentity) {
        if (!GetFileInformationByHandle(SourceHandle, &Source)) {
          R = W32Err(GetLastError());
          break;
        }
        if (!Source.nFileIndexLow && !Source.nFileIndexHigh) {
          R = STATUS_NOT_SUPPORTED;
          break;
        }
        HaveIdentity = TRUE;
      }
      PWSTR Name = malloc(NameSize + sizeof(WCHAR));
      if (!Name) {
        R = STATUS_NO_MEMORY;
        break;
      }
      memcpy(Name, Info->StreamName, NameSize);
      Name[Characters] = L'\0';
      R = CopyNamedStream(Src, Stage, Name, &Source, Buffer, Link);
      free(Name);
    }
    if (!Info->NextEntryOffset)
      break;
    Offset += EntrySize;
  }
  return R;
}

static NTSTATUS CopyNamedStreams(HANDLE Source, PCWSTR Src, PCWSTR Stage, COPY_BUFFER *Buffer) {
  if (!g_LowerHasStreams)
    return STATUS_SUCCESS;
  PVOID List;
  DWORD Capacity;
  NTSTATUS R = QueryBackingStreams(Source, &List, &Capacity);
  if (NT_SUCCESS(R) && List)
    R = CopyStreamList(Source, Src, Stage, Buffer, List, Capacity, FALSE);
  free(List);
  return R;
}

static NTSTATUS CopyLinkStreams(HANDLE Source, PCWSTR Src, PCWSTR Stage) {
  if (!g_LowerHasStreams)
    return STATUS_SUCCESS;
  PVOID List;
  DWORD Capacity;
  NTSTATUS R = QueryBackingStreams(Source, &List, &Capacity);
  if (NT_SUCCESS(R) && List) {
    COPY_BUFFER Buffer = {malloc(COPY_BUF_SIZE), COPY_BUF_SIZE};
    R = Buffer.Data ? CopyStreamList(Source, Src, Stage, &Buffer, List, Capacity, TRUE) : STATUS_NO_MEMORY;
    free(Buffer.Data);
  }
  free(List);
  return R;
}

/* A short or failing EA query never publishes a partial attribute list. */
static NTSTATUS QueryBackingEas(HANDLE Source, PVOID Buffer, ULONG Capacity, PULONG Length) {
  *Length = 0;
  IO_STATUS_BLOCK Io = {0};
  NTSTATUS R = g_QueryEa(Source, &Io, Buffer, Capacity, FALSE, NULL, 0, NULL, TRUE);
  if (R == STATUS_NO_EAS_ON_FILE || R == STATUS_NO_MORE_EAS)
    return STATUS_SUCCESS;
  if (!NT_SUCCESS(R))
    return R;
  if (Io.Information > Capacity)
    return STATUS_EA_CORRUPT_ERROR;
  *Length = (ULONG)Io.Information;
  return STATUS_SUCCESS;
}

static NTSTATUS SetBackingEas(HANDLE Stage, PVOID Buffer, ULONG Length) {
  IO_STATUS_BLOCK Io = {0};
  return g_SetEa(Stage, &Io, Buffer, Length);
}

static NTSTATUS CopyFileEas(HANDLE Source, HANDLE Stage, PVOID Buffer) {
  ULONG Length;
  NTSTATUS R = QueryBackingEas(Source, Buffer, OVL_EA_CAPACITY, &Length);
  return NT_SUCCESS(R) && Length ? SetBackingEas(Stage, Buffer, Length) : R;
}

/* Populate streams and EAs off-name. Keep the direct create path for
   lower directories that have neither. */
static NTSTATUS StageDirectoryMetadata(HANDLE Source, PCWSTR Lower, PCWSTR Upper,
                                        SECURITY_ATTRIBUTES *Sa, FILE_BASIC_INFO *Basic,
                                        PBOOLEAN Handled) {
  PVOID List = NULL, Eas = NULL;
  COPY_BUFFER Buffer = {NULL, COPY_BUF_SIZE};
  DWORD Capacity = 0;
  ULONG EaLength = 0;
  PWSTR Dir = NULL, Stage = NULL;
  NTSTATUS R = STATUS_SUCCESS;
  if (g_LowerHasStreams)
    R = QueryBackingStreams(Source, &List, &Capacity);
  if (NT_SUCCESS(R) && g_LowerHasEas) {
    Eas = malloc(OVL_EA_CAPACITY);
    R = Eas ? QueryBackingEas(Source, Eas, OVL_EA_CAPACITY, &EaLength) : STATUS_NO_MEMORY;
  }
  if (!NT_SUCCESS(R) || (!List && !EaLength))
    goto done;

  *Handled = TRUE;
  if (List && !(Buffer.Data = malloc(Buffer.Capacity)))
    R = STATUS_NO_MEMORY;
  else
    R = EnsureStageDirectory(&Dir);
  HANDLE H;
  if (NT_SUCCESS(R)) {
    DWORD Access = DELETE | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE |
        (EaLength ? FILE_WRITE_EA : 0);
    for (int I = 0; I < 16; ++I) {
      free(Stage);
      Stage = NewStagePath(Dir, L".dir");
      if (!Stage) {
        R = STATUS_NO_MEMORY;
        break;
      }
      /* Protect the new stage from startup cleanup from the instant it exists. */
      R = CreateBackingFile(Stage, FILE_DIRECTORY_FILE,
                            Access, FILE_ATTRIBUTE_NORMAL, Sa->lpSecurityDescriptor,
                            0, NULL, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, &H);
      if (R != STATUS_OBJECT_NAME_COLLISION)
        break;
    }
  }
  if (NT_SUCCESS(R)) {
    R = EaLength ? SetBackingEas(H, Eas, EaLength) : STATUS_SUCCESS;
    if (NT_SUCCESS(R) && List)
      R = CopyStreamList(Source, Lower, Stage, &Buffer, List, Capacity, FALSE);
    if (NT_SUCCESS(R) &&
        !SetFileInformationByHandle(H, FileBasicInfo, Basic, sizeof *Basic))
      R = W32Err(GetLastError());
    BOOLEAN Publishing = NT_SUCCESS(R);
    if (Publishing)
      R = RenameUpperHandle(H, Upper, FALSE);
    if (!NT_SUCCESS(R)) {
      DiscardLinkStage(H); /* Disposition targets the staged directory handle. */
      if (Publishing && R == STATUS_OBJECT_NAME_COLLISION)
        R = CheckUpperDirectoryCollision(Upper);
    } else
      CloseHandle(H);
  }
done:
  free(Stage);
  free(Dir);
  free(Buffer.Data);
  free(List);
  free(Eas);
  return R;
}

/* 底层文件数据流复制 (用于 copy-up) */
static HANDLE OpenCopySource(PCWSTR Src) {
  return CreateFileW(Src, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
}

/* Populate the private stage before publishing anything at the final name.
   Only a confirmed overwrite may omit the unnamed stream. */
static NTSTATUS StageOpenedFile(PCWSTR Src, HANDLE Sh, DWORD SrcAttr,
                                const FILE_BASIC_INFO *Times, BOOLEAN CopyData, PHANDLE Stage) {
  NTSTATUS R;
  COPY_SECURITY Security;
  R = GetCopySecurity(Src, Sh, &Security);
  if (!NT_SUCCESS(R)) {
    return R;
  }
  SECURITY_ATTRIBUTES Sa = {sizeof Sa, &Security.Descriptor, FALSE};
  HANDLE Dh;
  PWSTR StagePath;
  R = CreateCopyStage(&Sa, !CopyData, &Dh, &StagePath);
  free(Security.Heap);
  if (!NT_SUCCESS(R)) {
    return R;
  }
  DWORD Initial = SrcAttr & FILE_ATTRIBUTE_SPARSE_FILE ? COPY_BUF_SIZE : COPY_START_SIZE;
  COPY_BUFFER Buf = {malloc(Initial), Initial};
  R = !Buf.Data ? STATUS_NO_MEMORY : !CopyData ? STATUS_SUCCESS :
      SrcAttr & FILE_ATTRIBUTE_SPARSE_FILE ? CopySparseBytes(Sh, Dh, &Buf) :
                                            CopyStreamBytes(Sh, Dh, &Buf);
  if (NT_SUCCESS(R) && g_LowerHasEas)
    R = CopyFileEas(Sh, Dh, Buf.Data);
  if (NT_SUCCESS(R))
    R = CopyNamedStreams(Sh, Src, StagePath, &Buf);
  free(StagePath);
  free(Buf.Data);
  if (NT_SUCCESS(R)) {
    FILE_BASIC_INFO Info = *Times;
    Info.ChangeTime.QuadPart = 0;
    Info.FileAttributes = SrcAttr & (FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
        FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE);
    if (!Info.FileAttributes)
      Info.FileAttributes = FILE_ATTRIBUTE_NORMAL;
    if (!SetFileInformationByHandle(Dh, FileBasicInfo, &Info, sizeof Info))
      R = W32Err(GetLastError());
  }
  if (!NT_SUCCESS(R)) {
    DiscardLinkStage(Dh);
    return R;
  }
  *Stage = Dh;
  return STATUS_SUCCESS;
}

/* The caller owns the source handle and its read position. */
static NTSTATUS CopyOpenedFile(PCWSTR Src, HANDLE Sh, DWORD SrcAttr,
                               const FILE_BASIC_INFO *Times, PCWSTR Dst) {
  HANDLE Stage;
  NTSTATUS R = StageOpenedFile(Src, Sh, SrcAttr, Times, TRUE, &Stage);
  if (!NT_SUCCESS(R))
    return R;
  R = RenameUpperHandle(Stage, Dst, FALSE);
  if (!NT_SUCCESS(R)) {
    DiscardLinkStage(Stage); /* Never delete the final name on collision. */
    if (R == STATUS_OBJECT_NAME_COLLISION) {
      DWORD Attr = GetFileAttributesW(Dst);
      if (Attr != INVALID_FILE_ATTRIBUTES &&
          !(Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
        R = STATUS_SUCCESS;
    }
  } else
    CloseHandle(Stage);
  return R;
}

static NTSTATUS CopyFileRaw(PCWSTR Src, DWORD SrcAttr, PCWSTR Dst) {
  HANDLE Sh = OpenCopySource(Src);
  if (Sh == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  FILETIME C, A, W;
  NTSTATUS R;
  if (GetFileTime(Sh, &C, &A, &W)) {
    FILE_BASIC_INFO Times = {0};
    Times.CreationTime.QuadPart = ((UINT64)C.dwHighDateTime << 32) | C.dwLowDateTime;
    Times.LastAccessTime.QuadPart = ((UINT64)A.dwHighDateTime << 32) | A.dwLowDateTime;
    Times.LastWriteTime.QuadPart = ((UINT64)W.dwHighDateTime << 32) | W.dwLowDateTime;
    R = CopyOpenedFile(Src, Sh, SrcAttr, &Times, Dst);
  } else
    R = W32Err(GetLastError());
  CloseHandle(Sh);
  return R;
}
