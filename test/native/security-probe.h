/* Restricted upper directory and DACL mutation probes. */
static int TestRestrictedUpper(PCWSTR Mount, PCWSTR Upper) {
  const DWORD Mask = FILE_NAMED_STREAMS | FILE_SUPPORTS_EXTENDED_ATTRIBUTES;
  DWORD Backing = 0, Advertised = 0;
  if (!QueryVolumeFlags(Upper, &Backing) || !QueryVolumeFlags(Mount, &Advertised) ||
      ((Backing | Advertised) & Mask) || !(Advertised & FILE_PERSISTENT_ACLS))
    return 212;

  PWSTR Ads = StrCat2(Mount, L"\\with-stream:payload");
  PWSTR Plain = StrCat2(Mount, L"\\plain-upper");
  PWSTR EaFile = StrCat2(Mount, L"\\with-ea");
  if (!Ads || !Plain || !EaFile || !LoadEaFunctions())
    return 213;
  HANDLE H = CreateFileW(Ads, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (H != INVALID_HANDLE_VALUE) {
    CloseHandle(H);
    return 214;
  }
  /* Query a lower file with real EAs; set on an already-upper file so
     a denied request cannot be confused with access or copy-up failure. */
  BYTE Entry[] = {0,0,0,0, 0,4,1,0, 'T','E','S','T',0, 1};
  IO_STATUS_BLOCK Io = {0};
  H = CreateFileW(EaFile, FILE_READ_EA | SYNCHRONIZE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 215;
  ULONG Buffer[64];
  NTSTATUS Query = g_QueryEa(H, &Io, Buffer, sizeof Buffer, FALSE, NULL, 0, NULL, TRUE);
  CloseHandle(H);
  H = CreateFileW(Plain, FILE_WRITE_EA | SYNCHRONIZE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 215;
  NTSTATUS Set = g_SetEa(H, &Io, Entry, sizeof Entry);
  CloseHandle(H);
  printf("Restricted upper: backing=0x%08lX overlay=0x%08lX EA query=%08lX set=%08lX\n",
         Backing, Advertised, (ULONG)Query, (ULONG)Set);
  free(EaFile);
  free(Plain);
  free(Ads);
  return Query == STATUS_INVALID_DEVICE_REQUEST &&
      Set == STATUS_INVALID_DEVICE_REQUEST ? 0 : 216;
}

static int ProbeLinkStream(PCWSTR Path, BOOL Write, PCWSTR Value) {
  PWSTR Stream = StrCat2(Path, L":LinkMeta:$DATA");
  if (!Stream)
    return 227;
  DWORD Flags = FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS;
  HANDLE H = CreateFileW(Stream, Write ? GENERIC_WRITE : GENERIC_READ, OVL_SHARE, NULL,
                          Write ? CREATE_NEW : OPEN_EXISTING, Flags, NULL);
  free(Stream);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Native no-follow ADS open failed: %lu\n", GetLastError());
    return 228;
  }
  CHAR Expected[128], Observed[128] = {0};
  int Length = WideCharToMultiByte(CP_UTF8, 0, Value, -1, Expected, sizeof Expected, NULL, NULL) - 1;
  DWORD Count = 0;
  BOOL Ok = Length >= 0 && (Write
      ? WriteFile(H, Expected, (DWORD)Length, &Count, NULL)
      : ReadFile(H, Observed, sizeof Observed, &Count, NULL));
  CloseHandle(H);
  if (!Ok || Count != (DWORD)Length || (!Write && memcmp(Expected, Observed, Count))) {
    fprintf(stderr, "Native no-follow ADS %ls mismatch: %ls\n", Write ? L"write" : L"read", Path);
    return 229;
  }
  return 0;
}

static BOOL NoLinkStages(void) {
  PWSTR Pattern = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR L"\\*.lnk");
  if (!Pattern)
    return FALSE;
  WIN32_FIND_DATAW Data;
  HANDLE Find = FindFirstFileW(Pattern, &Data);
  DWORD Error = GetLastError();
  free(Pattern);
  if (Find == INVALID_HANDLE_VALUE)
    return MissingPath(Error);
  FindClose(Find);
  return FALSE;
}

static int TestLowerLinkDaclRetry(BOOL Directory, PCWSTR Sddl) {
  static WCHAR FileName[] = L"\\acl-lower-retry-file", DirName[] = L"\\acl-lower-retry-dir";
  PWSTR Name = Directory ? DirName : FileName;
  SECURITY_INFORMATION Info = DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
  PSECURITY_DESCRIPTOR Sd;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(Sddl, SDDL_REVISION_1, &Sd, NULL))
    return 230;
  FSP_FSCTL_OPEN_FILE_INFO OpenInfo = {0};
  PVOID Context = NULL;
  NTSTATUS R = OvlOpen(NULL, Name, FILE_OPEN_REPARSE_POINT |
                      (Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE),
                      WRITE_DAC | READ_CONTROL | ProbeAccess, &Context, &OpenInfo.FileInfo);
  if (!NT_SUCCESS(R)) {
    LocalFree(Sd);
    return 231;
  }
  OVL_DESC *Desc = Context;
  HANDLE Original = Desc->Handle;
  PWSTR Marker = WhiteoutPathOf(Name);
  int Result = 232;
  if (!Marker || Desc->UpperExists || !Desc->IsLink)
    goto done;

  SawStagedDacl = FALSE;
  FailStagedDacl = TRUE;
  R = OvlSetSecurity(NULL, Desc, Info, Sd);
  FailStagedDacl = FALSE;
  if (R != W32Err(ERROR_WRITE_FAULT) || !SawStagedDacl ||
      Desc->Handle != Original || Desc->UpperExists || !NoLinkStages() ||
      GetFileAttributesW(Desc->UpperPath) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto done;

  Result = 233;
  DirectoryCollisionPath = Desc->UpperPath;
  DirectoryCollisionFile = !Directory;
  R = OvlSetSecurity(NULL, Desc, Info, Sd);
  DirectoryCollisionPath = NULL;
  DirectoryCollisionFile = FALSE;
  DWORD Attr = GetFileAttributesW(Desc->UpperPath);
  if (R != STATUS_OBJECT_NAME_COLLISION || Desc->Handle != Original || Desc->UpperExists ||
      Attr == INVALID_FILE_ATTRIBUTES || (Attr & FILE_ATTRIBUTE_REPARSE_POINT) ||
      !!(Attr & FILE_ATTRIBUTE_DIRECTORY) != Directory || !NoLinkStages() ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    goto done;
  if (!(Directory ? RemoveDirectoryW(Desc->UpperPath) : DeleteFileW(Desc->UpperPath)))
    goto done;

  Result = 234;
  R = OvlSetSecurity(NULL, Desc, Info, Sd);
  if (NT_SUCCESS(R) && Desc->UpperExists && Desc->Handle != Original && NoLinkStages() &&
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    Result = 0;
done:
  if (Result)
    fprintf(stderr, "Lower link DACL retry probe %d: status=0x%08lX\n", Result, (ULONG)R);
  free(Marker);
  OvlClose(NULL, Desc);
  LocalFree(Sd);
  return Result;
}

static int GetMountedDacl(PCWSTR Path) {
  HANDLE H = CreateFileW(Path, READ_CONTROL, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Could not open test path for READ_CONTROL: %lu\n", GetLastError());
    return 223;
  }
  SIZE_T Size = 0;
  NTSTATUS R = ReadSecurity(H, NULL, &Size);
  PSECURITY_DESCRIPTOR Sd = R == STATUS_BUFFER_OVERFLOW ? malloc(Size) : NULL;
  if (Sd)
    R = ReadSecurity(H, Sd, &Size);
  CloseHandle(H);
  PWSTR Sddl;
  BOOL Ok = Sd && NT_SUCCESS(R) && ConvertSecurityDescriptorToStringSecurityDescriptorW(
      Sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &Sddl, NULL);
  if (Ok) {
    wprintf(L"%ls\n", Sddl);
    LocalFree(Sddl);
  } else
    fprintf(stderr, "Could not read test DACL: 0x%08lX\n", (ULONG)R);
  free(Sd);
  return Ok ? 0 : 224;
}

static int SetMountedDacl(PCWSTR Path, PCWSTR Sddl, BOOL ReadOnly, BOOL LowerLink) {
  PSECURITY_DESCRIPTOR Sd;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(Sddl, SDDL_REVISION_1, &Sd, NULL)) {
    fprintf(stderr, "Could not parse test DACL: %lu\n", GetLastError());
    return 220;
  }
  HANDLE H = CreateFileW(Path, ReadOnly ? READ_CONTROL : WRITE_DAC, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    DWORD Error = GetLastError();
    LocalFree(Sd);
    if (LowerLink && Error == ERROR_ACCESS_DENIED)
      return 0;
    fprintf(stderr, "Could not open test path for DACL probe: %lu\n", Error);
    return 221;
  }
  BOOL Ok = SetKernelObjectSecurity(H, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, Sd);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(H);
  LocalFree(Sd);
  if (LowerLink ? Error == ERROR_NOT_SUPPORTED : (ReadOnly ? Error == ERROR_ACCESS_DENIED : Ok))
    return 0;
  fprintf(stderr, "Unexpected DACL update result (read only=%d): %lu\n", ReadOnly, Error);
  return 222;
}

#define TEST_LAST_WRITE 126227808000000000LL
#define TEST_FIRST_CHANGE 129067776000000000LL
#define TEST_FINAL_CHANGE 132223104000000000LL

static BOOL ReadBasic(HANDLE H, FILE_BASIC_INFO *Info) {
  return GetFileInformationByHandleEx(H, FileBasicInfo, Info, sizeof *Info);
}
