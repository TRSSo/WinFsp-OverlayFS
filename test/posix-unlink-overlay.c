/* A CI-only mount: exercise WinFsp's live-handle unlink dispatch without
   advertising the combined POSIX unlink/rename capability in release builds. */
#include <winfsp/winfsp.h>

static NTSTATUS CreatePosixProbeMount(PWSTR Device, const FSP_FSCTL_VOLUME_PARAMS *Params,
    const FSP_FILE_SYSTEM_INTERFACE *Interface, FSP_FILE_SYSTEM **Fs);

#define FspFileSystemCreate CreatePosixProbeMount
#include "../ovlfs.c"
#undef FspFileSystemCreate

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
