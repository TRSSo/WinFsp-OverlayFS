/* A CI-only mount: exercise WinFsp's live-handle unlink dispatch without
   advertising the combined POSIX unlink/rename capability in release builds. */
#include <winfsp/winfsp.h>

static NTSTATUS CreatePosixProbeMount(PWSTR Device, const FSP_FSCTL_VOLUME_PARAMS *Params,
    const FSP_FILE_SYSTEM_INTERFACE *Interface, FSP_FILE_SYSTEM **Fs);

static BOOL WINAPI MovePosixProbeFile(PCWSTR From, PCWSTR To, DWORD Flags);

#define FspFileSystemCreate CreatePosixProbeMount
#define MoveFileExW MovePosixProbeFile
#include "../ovlfs.c"
#undef MoveFileExW
#undef FspFileSystemCreate

#include "posix-rename.h"

/* Substitute only the backing move for the POSIX rename fixtures.
   OvlRename still checks collisions, publishes whiteouts and updates paths. */
static BOOL WINAPI MovePosixProbeFile(PCWSTR From, PCWSTR To, DWORD Flags) {
  PCWSTR Src = wcsrchr(From, L'\\'), Dst = wcsrchr(To, L'\\');
  if (!(Flags & MOVEFILE_REPLACE_EXISTING) || !Src || !Dst)
    return MoveFileExW(From, To, Flags);

  static const WCHAR OfficialDir[] = L"\\official-posix-rename_ex_test";
  const SIZE_T DirLen = ARRAYSIZE(OfficialDir) - 1;
  BOOL NamedProbe = !wcsncmp(Src + 1, L"posix-rename-", 13) &&
                   !wcsncmp(Dst + 1, L"posix-rename-", 13);
  /* The driver rejects the official legacy/no-sharing variants before
     dispatch. Only the allowed replacement needs the native backing move. */
  BOOL OfficialProbe = !wcscmp(Src + 1, L"file2") && !wcscmp(Dst + 1, L"file0") &&
      (SIZE_T)(Src - From) >= DirLen && Src - From == Dst - To &&
      !wcsncmp(From, To, (SIZE_T)(Src - From)) &&
      !wcsncmp(Src - DirLen, OfficialDir, DirLen);
  if (!NamedProbe && !OfficialProbe)
    return MoveFileExW(From, To, Flags);

  HANDLE H = CreateFileW(From, DELETE, OVL_SHARE, NULL, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  NTSTATUS R = ProbePosixReplacePath(H, From, To);
  CloseHandle(H);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "POSIX backing rename failed: %ls 0x%08lX\n", From, (ULONG)R);
    SetLastError(FspWin32FromNtStatus(R));
    return FALSE;
  }
  return TRUE;
}


static VOID CleanupPosixProbe(FSP_FILE_SYSTEM *Fs, PVOID Context, PCWSTR Name, ULONG Flags) {
  OVL_DESC *Desc = Context;
  if (!(Flags & FspCleanupDelete) || Desc->IsDirectory || Desc->IsLink || Desc->IsStream ||
      wcsncmp(Desc->RelName, L"\\posix-probe-", 13)) {
    OvlCleanup(Fs, Context, Name, Flags);
    return;
  }

  HANDLE Marker = NULL;
  OVL_DESC View = *Desc;
  PWSTR Temporary = NULL;
  NTSTATUS R = ResolveMutationLower(&View, &Temporary);
  if (NT_SUCCESS(R) && View.LowerAttributes != INVALID_FILE_ATTRIBUTES)
    R = PrepareWhiteout(View.RelName, &Marker);
  if (NT_SUCCESS(R) && View.UpperExists) {
    /* Only the fixture's DELETE-only handle reaches this branch; the data
       handle stays open, and we never set disposition on the lower. */
    ULONG Disposition = 3; /* DELETE | POSIX_SEMANTICS */
    if (!(Desc->GrantedAccess & DELETE) ||
        (Desc->GrantedAccess & (FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA))) {
      R = STATUS_INVALID_PARAMETER;
    } else if (!SetFileInformationByHandle(Desc->Handle, FileDispositionInfoEx,
                                          &Disposition, sizeof Disposition)) {
      R = W32Err(GetLastError());
    } else {
      CloseHandle(Desc->Handle);
      Desc->Handle = INVALID_HANDLE_VALUE;
    }
  }
  R = FinishWhiteout(Marker, R);
  free(Temporary);
  if (!NT_SUCCESS(R))
    fprintf(stderr, "POSIX probe cleanup failed: %ls 0x%08lX\n", Desc->RelName, (ULONG)R);
}

static NTSTATUS CreatePosixProbeMount(PWSTR Device, const FSP_FSCTL_VOLUME_PARAMS *Params,
    const FSP_FILE_SYSTEM_INTERFACE *Interface, FSP_FILE_SYSTEM **Fs) {
  static FSP_FILE_SYSTEM_INTERFACE ProbeInterface;
  ProbeInterface = *Interface;
  ProbeInterface.Cleanup = CleanupPosixProbe;
  FSP_FSCTL_VOLUME_PARAMS ProbeParams = *Params;
  ProbeParams.SupportsPosixUnlinkRename = 1;
  return FspFileSystemCreate(Device, &ProbeParams, &ProbeInterface, Fs);
}
