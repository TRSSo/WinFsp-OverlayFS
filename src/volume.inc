/* ------------------------------------------------------------------ */
/* 文件系统操作实现                                                   */
/* ------------------------------------------------------------------ */

/* 获取卷信息 (总大小、可用空间、卷标等) */
static NTSTATUS QueryUpperVolumeSpace(FSP_FSCTL_VOLUME_INFO *VolumeInfo) {
  ULARGE_INTEGER FreeAvail, Total;
  if (!GetDiskFreeSpaceExW(g_UpperRoot, &FreeAvail, &Total, NULL))
    return W32Err(GetLastError());
  memset(VolumeInfo, 0, sizeof *VolumeInfo);
  VolumeInfo->TotalSize = Total.QuadPart;
  VolumeInfo->FreeSize = FreeAvail.QuadPart;
  return STATUS_SUCCESS;
}

/* The caller holds the label lock while taking this snapshot. */
static VOID CopyVolumeLabel(FSP_FSCTL_VOLUME_INFO *VolumeInfo) {
  VolumeInfo->VolumeLabelLength = (UINT16)(wcslen(g_Label) * sizeof(WCHAR));
  memcpy(VolumeInfo->VolumeLabel, g_Label, VolumeInfo->VolumeLabelLength);
}

static NTSTATUS OvlGetVolumeInfo(FSP_FILE_SYSTEM *Fs,
                                 FSP_FSCTL_VOLUME_INFO *VolumeInfo) {
  (void)Fs;
  NTSTATUS R = QueryUpperVolumeSpace(VolumeInfo);
  if (NT_SUCCESS(R)) {
    AcquireSRWLockShared(&g_LabelLock);
    CopyVolumeLabel(VolumeInfo);
    ReleaseSRWLockShared(&g_LabelLock);
  }
  return R;
}

static NTSTATUS OvlSetVolumeLabel(FSP_FILE_SYSTEM *Fs, PWSTR VolumeLabel,
                                  FSP_FSCTL_VOLUME_INFO *VolumeInfo) {
  (void)Fs;
  /* A failing SetVolumeLabel must leave the previously visible label intact. */
  NTSTATUS R = QueryUpperVolumeSpace(VolumeInfo);
  if (NT_SUCCESS(R)) {
    AcquireSRWLockExclusive(&g_LabelLock);
    wcsncpy_s(g_Label, ARRAYSIZE(g_Label), VolumeLabel, _TRUNCATE);
    CopyVolumeLabel(VolumeInfo);
    ReleaseSRWLockExclusive(&g_LabelLock);
  }
  return R;
}

