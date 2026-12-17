/* 将单个文件或目录从 lower 层 copy-up 到 upper 层 */
static NTSTATUS CopyUpOne(PCWSTR Lower, PCWSTR Upper, BOOLEAN RegularHint) {
  if (RegularHint) {
    HANDLE Sh = OpenCopySource(Lower);
    if (Sh != INVALID_HANDLE_VALUE) {
      FILE_BASIC_INFO Basic;
      if (GetFileInformationByHandleEx(Sh, FileBasicInfo, &Basic, sizeof Basic) &&
          Basic.FileAttributes &&
          !(Basic.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        NTSTATUS R = CopyOpenedFile(Lower, Sh, Basic.FileAttributes, &Basic, Upper);
        CloseHandle(Sh);
        return R;
      }
      CloseHandle(Sh);
    }
    /* A hint is not authority: reclassify directories, links and failed
       queries using the original path, access and error handling. */
  }
  DWORD LowerAttr = GetFileAttributesW(Lower);
  if (LowerAttr == INVALID_FILE_ATTRIBUTES)
    return W32Err(GetLastError());
  if (LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT)
    return STATUS_NOT_SUPPORTED;
  if (LowerAttr & FILE_ATTRIBUTE_DIRECTORY)
    return CopyUpperDirectory(Lower, LowerAttr, Upper);
  return CopyFileRaw(Lower, LowerAttr, Upper);
}

/* 释放 copy-up 引擎的引用计数并清理资源 */
static VOID CopyUpRelease(OVL_COPYUP *Cu) {
  EnterCriticalSection(&g_CopyUpCs);
  if (--Cu->Refs == 0) {
    LeaveCriticalSection(&g_CopyUpCs);
    CloseHandle(Cu->Event);
    free(Cu->Path);
    free(Cu);
    return;
  }
  LeaveCriticalSection(&g_CopyUpCs);
}

/* 并发安全的 copy-up 执行函数 (同路径并发去重) */
static NTSTATUS CopyUpPathWithHint(PCWSTR Lower, PCWSTR Upper, BOOLEAN RegularHint) {
  OVL_COPYUP *Cu, **Slot;
  BOOLEAN Mine = FALSE;
  EnterCriticalSection(&g_CopyUpCs);
  for (Cu = g_CopyUps; Cu; Cu = Cu->Next)
    if (_wcsicmp(Cu->Path, Upper) == 0) {
      Cu->Refs++;
      break;
    }
  if (!Cu) {
    Cu = calloc(1, sizeof *Cu);
    if (!Cu) {
      LeaveCriticalSection(&g_CopyUpCs);
      return STATUS_NO_MEMORY;
    }
    Cu->Path = StrDup(Upper);
    Cu->Event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!Cu->Path || !Cu->Event) {
      free(Cu->Path);
      CloseHandle(Cu->Event);
      free(Cu);
      LeaveCriticalSection(&g_CopyUpCs);
      return STATUS_NO_MEMORY;
    }
    Cu->Refs = 1;
    Cu->Next = g_CopyUps;
    g_CopyUps = Cu;
    Mine = TRUE;
  }
  LeaveCriticalSection(&g_CopyUpCs);

  NTSTATUS R;
  if (Mine) {
    R = CopyUpOne(Lower, Upper, RegularHint);
    EnterCriticalSection(&g_CopyUpCs);
    Cu->Status = R;
    for (Slot = &g_CopyUps; *Slot != Cu; Slot = &(*Slot)->Next)
      ;
    *Slot = Cu->Next;
    LeaveCriticalSection(&g_CopyUpCs);
    SetEvent(Cu->Event);
  } else {
    WaitForSingleObject(Cu->Event, INFINITE);
    R = Cu->Status;
  }
  CopyUpRelease(Cu);
  return R;
}

static NTSTATUS CopyUpPath(PCWSTR Lower, PCWSTR Upper) {
  return CopyUpPathWithHint(Lower, Upper, FALSE);
}

/* 确保描述符指向的文件在 upper 层可写 (必要时触发 copy-up 并替换句柄) */
static NTSTATUS EnsureUpperWritable(OVL_DESC *Desc) {
  if (Desc->IsLink)
    return STATUS_NOT_SUPPORTED;
  if (Desc->UpperExists)
    return STATUS_SUCCESS;
  if (Desc->IsStream)
    return STATUS_ACCESS_DENIED; /* Writable stream handles must already be upper-backed. */
  if (!Desc->LowerPath)
    return STATUS_OBJECT_NAME_NOT_FOUND;
  NTSTATUS R = EnsureUpperParents(Desc->RelName);
  if (!NT_SUCCESS(R))
    return R;
  R = CopyUpPath(Desc->LowerPath, Desc->UpperPath);
  if (!NT_SUCCESS(R))
    return R;
  HANDLE Nh = OpenUnderlying(Desc->UpperPath, Desc->IsDirectory, Desc->GrantedAccess,
                             WriteThroughOption(Desc));
  if (Nh == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  CloseHandle(Desc->Handle);
  Desc->Handle = Nh;
  Desc->UpperExists = TRUE;
  return STATUS_SUCCESS;
}

