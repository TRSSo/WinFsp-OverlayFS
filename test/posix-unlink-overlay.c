/* A CI-only mount: exercise WinFsp's live-handle unlink dispatch without
   advertising the combined POSIX unlink/rename capability in release builds. */
#include <winfsp/winfsp.h>

static NTSTATUS CreatePosixProbeMount(PWSTR Device, const FSP_FSCTL_VOLUME_PARAMS *Params,
    const FSP_FILE_SYSTEM_INTERFACE *Interface, FSP_FILE_SYSTEM **Fs);

#define FspFileSystemCreate CreatePosixProbeMount
#include "../ovlfs.c"
#undef FspFileSystemCreate

static NTSTATUS CreatePosixProbeMount(PWSTR Device, const FSP_FSCTL_VOLUME_PARAMS *Params,
    const FSP_FILE_SYSTEM_INTERFACE *Interface, FSP_FILE_SYSTEM **Fs) {
  FSP_FSCTL_VOLUME_PARAMS ProbeParams = *Params;
  ProbeParams.SupportsPosixUnlinkRename = 1;
  /* This mode needs every disposition request, including cancellation. */
  ProbeParams.PostDispositionWhenNecessaryOnly = 0;
  return FspFileSystemCreate(Device, &ProbeParams, Interface, Fs);
}
