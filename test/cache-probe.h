/* Mounted directory and stream cache probes. */
#define CACHE_TEST_STREAMS 12
#define CACHE_TEST_MAIN (1u << 31)

static PWSTR CacheTestStreamPath(PCWSTR Host, UINT Index) {
  WCHAR Suffix[24];
  swprintf_s(Suffix, ARRAYSIZE(Suffix), L":cached%02u:$DATA", Index);
  return StrCat2(Host, Suffix);
}

static BOOL WriteCacheTestStream(PCWSTR Host, UINT Index) {
  PWSTR Path = CacheTestStreamPath(Host, Index);
  if (!Path)
    return FALSE;
  HANDLE H = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
  free(Path);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE Buffer[CACHE_TEST_STREAMS + 1] = {0};
  DWORD Bytes;
  BOOL Ok = WriteFile(H, Buffer, Index + 1, &Bytes, NULL) && Bytes == Index + 1;
  CloseHandle(H);
  return Ok;
}

static BOOL ReplaceCacheTestStream(PCWSTR Host) {
  PWSTR Old = CacheTestStreamPath(Host, 2);
  if (!Old)
    return FALSE;
  BOOL Ok = DeleteFileW(Old) && WriteCacheTestStream(Host, CACHE_TEST_STREAMS);
  free(Old);
  return Ok;
}

/* Keep one public enumeration open across a backing change and expiry.
   A new enumeration must then see the new complete set. */
static BOOL ReadCacheTestListing(PCWSTR Path, PCWSTR Backing, DWORD Pause, PDWORD Mask) {
  *Mask = 0;
  WIN32_FIND_STREAM_DATA Data;
  HANDLE Find = FindFirstStreamW(Path, FindStreamInfoStandard, &Data, 0);
  if (Find == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "FindFirstStreamW failed: %lu\n", GetLastError());
    return FALSE;
  }
  DWORD Seen = 0, Count = 0, Error = ERROR_SUCCESS;
  BOOL Ok = TRUE;
  for (;;) {
    DWORD Bit = 0;
    if (!_wcsicmp(Data.cStreamName, L"::$DATA") && Data.StreamSize.QuadPart == 0)
      Bit = CACHE_TEST_MAIN;
    for (UINT I = 0; !Bit && I <= CACHE_TEST_STREAMS; I++) {
      WCHAR Name[24];
      swprintf_s(Name, ARRAYSIZE(Name), L":cached%02u:$DATA", I);
      if (!_wcsicmp(Data.cStreamName, Name) && Data.StreamSize.QuadPart == (LONGLONG)I + 1)
        Bit = 1u << I;
    }
    if (!Bit || (Seen & Bit)) {
      fprintf(stderr, "Unexpected stream in cache listing: %ls (%lld)\n",
              Data.cStreamName, Data.StreamSize.QuadPart);
      Ok = FALSE;
      break;
    }
    Seen |= Bit;
    if (Backing && ++Count == 4) {
      if (!ReplaceCacheTestStream(Backing)) {
        fprintf(stderr, "Backing stream replacement failed: %lu\n", GetLastError());
        Ok = FALSE;
        break;
      }
      Sleep(Pause);
    }
    if (!FindNextStreamW(Find, &Data)) {
      Error = GetLastError();
      break;
    }
  }
  BOOL Closed = FindClose(Find);
  *Mask = Seen;
  if (!Ok || Error != ERROR_HANDLE_EOF || !Closed)
    fprintf(stderr, "Stream listing failed: seen=%08lX last=%lu\n", Seen, Error);
  return Ok && Error == ERROR_HANDLE_EOF && Closed;
}

static int TestMountedStreamCache(BOOLEAN Directory, PCWSTR Path, PCWSTR Backing, DWORD Timeout) {
  if (Directory) {
    if (!CreateDirectoryW(Path, NULL))
      return 173;
  } else {
    HANDLE H = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (H == INVALID_HANDLE_VALUE)
      return 173;
    CloseHandle(H);
  }
  for (UINT I = 0; I < CACHE_TEST_STREAMS; I++)
    if (!WriteCacheTestStream(Path, I))
      return 174;
  HANDLE Keep = CreateFileW(Path, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                            FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (Keep == INVALID_HANDLE_VALUE)
    return 175;

  DWORD Before = ((1u << CACHE_TEST_STREAMS) - 1u) | (Directory ? 0 : CACHE_TEST_MAIN);
  DWORD After = (Before & ~(1u << 2)) | (1u << CACHE_TEST_STREAMS);
  DWORD Seen;
  const ULONGLONG Start = GetTickCount64();
  BOOL Ok = ReadCacheTestListing(Path, Backing, Timeout + 100, &Seen) && Seen == Before;
  if (Ok) {
    /* WinFsp evicts entries on its volume timer, not exactly at the first
       wall-clock tick after the requested TTL. Accept only the complete old
       or complete new snapshot, and require eventual refresh. */
    do {
      Ok = ReadCacheTestListing(Path, NULL, 0, &Seen);
      if (!Ok || Seen == After)
        break;
      if (Seen != Before || GetTickCount64() - Start >= Timeout + 5000u) {
        Ok = FALSE;
        break;
      }
      Sleep(100);
    } while (TRUE);
  }
  if (!Ok)
    fprintf(stderr, "Stream cache did not produce the required snapshot: %08lX -> %08lX, got %08lX\n",
            Before, After, Seen);
  else
    fprintf(stdout, "ADS cache refreshed within %llu ms\n",
            (unsigned long long)(GetTickCount64() - Start));
  CloseHandle(Keep);
  BOOL Removed = Directory ? RemoveDirectoryW(Path) : DeleteFileW(Path);
  return Ok && Removed ? 0 : 176;
}


/* Limit each directory query to a few records so the continuation reaches
   WinFsp after the timer, rather than draining a Win32 find buffer. */
static BOOL ReadDirectoryCacheBatch(HANDLE Dir, BOOL Restart, PDWORD Seen, PBOOL End) {
  union {
    FILE_ID_BOTH_DIR_INFO Align;
    BYTE Bytes[512];
  } Buffer;
  *End = FALSE;
  if (!GetFileInformationByHandleEx(Dir,
        Restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo,
        Buffer.Bytes, sizeof Buffer.Bytes)) {
    DWORD Error = GetLastError();
    if (Error == ERROR_NO_MORE_FILES) {
      *End = TRUE;
      return TRUE;
    }
    fprintf(stderr, "Directory cache query failed: %lu\n", Error);
    return FALSE;
  }

  const DWORD Header = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName);
  for (DWORD Offset = 0;;) {
    FILE_ID_BOTH_DIR_INFO *Entry = (PVOID)(Buffer.Bytes + Offset);
    DWORD Bytes = Entry->FileNameLength, Next = Entry->NextEntryOffset;
    if (Bytes > sizeof Buffer.Bytes - Offset - Header || Bytes % sizeof(WCHAR) ||
        (Next && (Next < Header + Bytes || Next % 8 ||
                  Next > sizeof Buffer.Bytes - Offset - Header)))
      return FALSE;
    if (!((Bytes == sizeof(WCHAR) && Entry->FileName[0] == L'.') ||
          (Bytes == 2 * sizeof(WCHAR) && !wmemcmp(Entry->FileName, L"..", 2)))) {
      DWORD Bit = 0;
      for (UINT I = 0; I <= CACHE_TEST_STREAMS; I++) {
        WCHAR Name[24];
        swprintf_s(Name, ARRAYSIZE(Name), L"cached%02u.txt", I);
        if (Bytes == wcslen(Name) * sizeof(WCHAR) &&
            !wmemcmp(Entry->FileName, Name, Bytes / sizeof(WCHAR)) &&
            Entry->EndOfFile.QuadPart == I + 1)
          Bit = 1u << I;
      }
      if (!Bit || (*Seen & Bit)) {
        fprintf(stderr, "Unexpected directory cache entry: %.*ls (%lld), seen=%08lX\n",
                (int)(Bytes / sizeof(WCHAR)), Entry->FileName,
                Entry->EndOfFile.QuadPart, *Seen);
        return FALSE;
      }
      *Seen |= Bit;
    }
    if (!Next)
      return TRUE;
    Offset += Next;
  }
}

static PWSTR CacheTestChildPath(PCWSTR Dir, UINT Index) {
  WCHAR Name[24];
  swprintf_s(Name, ARRAYSIZE(Name), L"\\cached%02u.txt", Index);
  return StrCat2(Dir, Name);
}

static BOOL WriteCacheTestChild(PCWSTR Dir, UINT Index) {
  PWSTR Path = CacheTestChildPath(Dir, Index);
  if (!Path)
    return FALSE;
  HANDLE H = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  free(Path);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE Buffer[CACHE_TEST_STREAMS + 1] = {0};
  DWORD Bytes;
  BOOL Ok = WriteFile(H, Buffer, Index + 1, &Bytes, NULL) && Bytes == Index + 1;
  CloseHandle(H);
  return Ok;
}

static HANDLE OpenDirectoryCacheTest(PCWSTR Path) {
  return CreateFileW(Path, FILE_LIST_DIRECTORY, OVL_SHARE, NULL, OPEN_EXISTING,
                     FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static BOOL FinishDirectoryCacheListing(HANDLE Dir, BOOL Restart, PDWORD Seen) {
  for (UINT Batch = 0; Batch < CACHE_TEST_STREAMS + 3; Batch++) {
    BOOL End;
    if (!ReadDirectoryCacheBatch(Dir, Restart, Seen, &End))
      return FALSE;
    if (End)
      return TRUE;
    Restart = FALSE;
  }
  return FALSE;
}

static int TestMountedDirectoryCache(PCWSTR Path, PCWSTR Backing, DWORD Timeout) {
  /* Odd entries are seeded only on the read-only lower. */
  for (UINT I = 0; I < CACHE_TEST_STREAMS; I += 2)
    if (!WriteCacheTestChild(Path, I))
      return 177;
  HANDLE Dir = OpenDirectoryCacheTest(Path);
  if (Dir == INVALID_HANDLE_VALUE)
    return 178;
  const DWORD Before = (1u << CACHE_TEST_STREAMS) - 1u;
  const DWORD After = (Before & ~(1u << 10)) | (1u << CACHE_TEST_STREAMS);
  DWORD Seen = 0;
  BOOL End;
  const ULONGLONG Start = GetTickCount64();
  BOOL Ok = ReadDirectoryCacheBatch(Dir, TRUE, &Seen, &End) && !End && Seen != Before;
  if (Ok) {
    PWSTR Removed = CacheTestChildPath(Backing, 10);
    Ok = Removed && DeleteFileW(Removed) && WriteCacheTestChild(Backing, CACHE_TEST_STREAMS);
    free(Removed);
  }
  if (Ok) {
    /* Allow the WinFsp volume timer to run while the cursor remains live. */
    Sleep(Timeout + 1100);
    Ok = FinishDirectoryCacheListing(Dir, FALSE, &Seen) && Seen == Before;
  }
  if (Ok) {
    do {
      HANDLE Fresh = OpenDirectoryCacheTest(Path);
      Seen = 0;
      Ok = Fresh != INVALID_HANDLE_VALUE;
      if (Ok) {
        Ok = FinishDirectoryCacheListing(Fresh, TRUE, &Seen);
        CloseHandle(Fresh);
      }
      if (!Ok || Seen == After)
        break;
      if (Seen != Before || GetTickCount64() - Start >= Timeout + 5000u) {
        Ok = FALSE;
        break;
      }
      Sleep(100);
    } while (TRUE);
  }
  CloseHandle(Dir);
  if (!Ok) {
    fprintf(stderr, "Directory cache snapshot mismatch: %08lX -> %08lX, got %08lX\n",
            Before, After, Seen);
    return 179;
  }
  return 0;
}
