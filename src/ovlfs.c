/*
 * ovlfs.c - WinFsp OverlayFS（upper 可写层 + lower 只读层）
 *
 * 语义:
 *   - 读: upper 优先, 其次 lower
 *   - 写: 首次以写方式打开时 copy-up 到 upper; 之后所有修改都在 upper
 *   - 删除/改名: lower 层条目用 upper 层中的 "<whiteout目录>\<名字>" 隐藏
 *   - 支持 EA、命名数据流及选定的重解析点，具体边界见 README
 *   - 不实现: SACL / 审计规则、硬链接
 *
 * 编译: scripts/build.ps1
 *
 * 运行:
 *   ovlfs -u C:\upper -l C:\lower -m O: [-i 1000] [-t 0] [-D 1]
 */

#include <limits.h>
#include <locale.h>
#include <stdio.h>
#include <windows.h>
#include <winioctl.h>
#include <winfsp/winfsp.h>

#ifndef OVL_BUILD_VERSION
#define OVL_BUILD_VERSION "v0.0.0"
#endif
#define OVL_NAME "OverlayFS " OVL_BUILD_VERSION
#define OVL_DISK_DEVICE_NAME L"WinFsp.Disk"

#define OVL_MAX_COMPONENT 255
#define WHITEOUT_DIR L"\uF03Awhiteout\uF02E"
#define COPY_STAGE_DIR L"\uF03Acopy-up\uF02E"
#define ROOT_LINK_PREFIX L"\uF03Aroot-link\uF02E"
#define COPY_BUF_SIZE (1024 * 1024)
#define OVL_EA_CAPACITY (64 * 1024)
#define ALLOC_UNIT ((UINT64)512 * 8)

/* Keep the implementation fragments in one translation unit. */
#include "state.inc"
#include "handles.inc"
#include "layer-lookup.inc"
#include "reparse-read.inc"
#include "merged-lookup.inc"
#include "copy-up-directories.inc"
#include "copy-up-staging.inc"
#include "copy-up-data.inc"
#include "copy-up.inc"
#include "whiteout.inc"
#include "directory-names.inc"
#include "volume.inc"
#include "delete-disposition.inc"
#include "security.inc"
#include "open-create.inc"
#include "directory-removal.inc"
#include "reparse-write.inc"
#include "cleanup.inc"
#include "file-io.inc"
#include "file-metadata.inc"
#include "rename.inc"
#include "directory-query.inc"

/* 分发器停止时的回调函数 (触发主线程退出) */
static VOID OvlDispatcherStopped(FSP_FILE_SYSTEM *Fs, BOOLEAN Normally) {
  (void)Fs;
  (void)Normally;
  SetEvent(g_StopEvent);
}

/* ------------------------------------------------------------------ */
/* 主程序                                                             */
/* ------------------------------------------------------------------ */

static HANDLE g_StopCompleteEvent;

/* 控制台控制事件处理函数 (处理 Ctrl+C、关闭控制台等事件) */
static BOOL WINAPI CtrlHandler(DWORD Type) {
  switch (Type) {
  case CTRL_C_EVENT:
  case CTRL_BREAK_EVENT:
  case CTRL_LOGOFF_EVENT:
  case CTRL_SHUTDOWN_EVENT:
    SetEvent(g_StopEvent);
    return TRUE;
  case CTRL_CLOSE_EVENT:
    /* Windows can terminate the process as soon as this handler returns.
       Allow the main thread to unmount, with a bounded wait. */
    SetEvent(g_StopEvent);
    WaitForSingleObject(g_StopCompleteEvent, 4000);
    return TRUE;
  }
  return FALSE;
}

/* 打印程序使用帮助信息 */
static VOID Usage(void) {
  fprintf(stderr, "WinFsp " OVL_NAME "\n"
                  "用法: ovlfs -u <顶层目录> -l <底层目录> [选项]\n"
                  "选项:\n"
                  "  -m <挂载点>   盘符或目录 (默认为自动选择)\n"
                  "  -i <毫秒>     内核元数据缓存超时 (默认值 1000)\n"
                  "  --posix       启用受支持的 POSIX 删除/替换 (默认关闭)\n"
                  "  -t <线程数>   分发线程数 (默认值 0)\n"
                  "  -d <级别>     调试日志级别\n"
                  "  -D <文件>     调试日志文件 (标准错误用 -)\n");
}

/* Numeric mount parameters are unsigned decimal Windows ULONG values. */
static BOOLEAN ParseMountNumber(PCWSTR Text, BOOLEAN AllowAllBits, PULONG Value) {
  if (AllowAllBits && wcscmp(Text, L"-1") == 0) {
    *Value = ULONG_MAX;
    return TRUE;
  }
  ULONG Result = 0;
  if (!*Text)
    return FALSE;
  for (; *Text; Text++) {
    if (*Text < L'0' || *Text > L'9')
      return FALSE;
    ULONG Digit = (ULONG)(*Text - L'0');
    if (Result > (ULONG_MAX - Digit) / 10)
      return FALSE;
    Result = Result * 10 + Digit;
  }
  *Value = Result;
  return TRUE;
}

/* Prefer an explicit relative path (e.g. .\\-data) for a dash-prefixed name. */
static BOOLEAN IsMountPathArgument(PCWSTR Text, BOOLEAN AllowStderr) {
  return Text[0] && (Text[0] != L'-' || (AllowStderr && !Text[1]));
}

/* On Windows the default WinFsp FUSE volume name is not specific to DwarFS.
   The driver publishes this root-only EA. It is a performance hint, not a
   reason to trust the result of any subsequent path resolution. */
static BOOLEAN DetectLowerParentBatch(void) {
  static const char Marker[] = "user.dwarfs.driver.pid";
  if (!g_LowerHasEas || !g_QueryNamedAttributes)
    return FALSE;
  PBYTE Buffer = malloc(OVL_EA_CAPACITY);
  if (!Buffer)
    return FALSE;
  HANDLE Root = OpenUnderlying(g_LowerRoot, TRUE, FILE_READ_EA, 0);
  ULONG Length = 0;
  if (Root != INVALID_HANDLE_VALUE) {
    if (QueryBackingEas(Root, Buffer, OVL_EA_CAPACITY, &Length) != STATUS_SUCCESS)
      Length = 0;
    CloseHandle(Root);
  }
  const ULONG Header = FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName);
  BOOLEAN Found = FALSE;
  for (PBYTE P = Buffer; Length >= Header + 1;) {
    PFILE_FULL_EA_INFORMATION Ea = (PFILE_FULL_EA_INFORMATION)P;
    ULONG Size = Header + Ea->EaNameLength + 1 + Ea->EaValueLength;
    if (Size > Length)
      break;
    if (Ea->EaNameLength == sizeof Marker - 1 && Ea->EaValueLength &&
        !memcmp(Ea->EaName, Marker, sizeof Marker)) {
      Found = TRUE;
      break;
    }
    ULONG Next = Ea->NextEntryOffset;
    if (Next < Size || Next > Length || (Next & (sizeof(ULONG) - 1)))
      break;
    P += Next;
    Length -= Next;
  }
  free(Buffer);
  return Found;
}

/* 程序主入口，解析参数、初始化 WinFsp 并启动文件系统 */
int wmain(int argc, wchar_t **argv) {
  setlocale(LC_ALL, ".UTF-8");
  SetConsoleCP(CP_UTF8);
  SetConsoleOutputCP(CP_UTF8);

  PWSTR UpperArg = 0, LowerArg = 0, MountPoint = 0, DebugLogFile = 0;
  ULONG InfoTimeout = 1000, Threads = 0, DebugLog = 0;
  BOOLEAN EnablePosix = FALSE;

  for (int i = 1; i < argc; i++) {
    if (wcscmp(argv[i], L"--posix") == 0) {
      EnablePosix = TRUE;
      continue;
    } else if (wcscmp(argv[i], L"-h") == 0) {
      Usage();
      return 0;
    } else if (i + 1 >= argc) {
      Usage();
      return 2;
    }
    PWSTR *Path = wcscmp(argv[i], L"-u") == 0 ? &UpperArg :
                  wcscmp(argv[i], L"-l") == 0 ? &LowerArg :
                  wcscmp(argv[i], L"-m") == 0 ? &MountPoint :
                  wcscmp(argv[i], L"-D") == 0 ? &DebugLogFile : NULL;
    if (Path) {
      if (!IsMountPathArgument(argv[i + 1], Path == &DebugLogFile)) {
        Usage();
        fprintf(stderr, "无效的路径参数: %ls\n", argv[i]);
        return 2;
      }
      *Path = argv[++i];
    } else {
      PULONG Value = wcscmp(argv[i], L"-i") == 0 ? &InfoTimeout :
                     wcscmp(argv[i], L"-t") == 0 ? &Threads :
                     wcscmp(argv[i], L"-d") == 0 ? &DebugLog : NULL;
      if (!Value || !ParseMountNumber(argv[i + 1], Value != &Threads, Value)) {
        Usage();
        if (Value)
          fprintf(stderr, "无效的数值参数: %ls（需要 0 到 4294967295 的十进制整数%s）\n",
                  argv[i], Value == &Threads ? "" : "，也接受 -1");
        return 2;
      }
      i++;
    }
  }
  if (!UpperArg || !LowerArg) {
    Usage();
    return 2;
  }

  g_UpperRoot = NormalizeRootDir(UpperArg);
  if (!g_UpperRoot) {
    fprintf(stderr, "无效的顶层目录\n");
    return 1;
  }
  g_LowerRoot = NormalizeRootDir(LowerArg);
  if (!g_LowerRoot) {
    fprintf(stderr, "无效的底层目录: %ls\n", LowerArg);
    return 1;
  }

  PWSTR UpperResolved, LowerResolved;
  DWORD RootError = CheckBackingRoot(g_UpperRoot, FILE_ADD_FILE, &UpperResolved);
  if (RootError != ERROR_SUCCESS) {
    fprintf(stderr, "顶层目录无法使用: %ls (错误码: %lu)\n", g_UpperRoot, RootError);
    return 1;
  }
  RootError = CheckBackingRoot(g_LowerRoot, 0, &LowerResolved);
  BOOLEAN SameRoot = !wcscmp(g_UpperRoot, g_LowerRoot) ||
                     (UpperResolved && LowerResolved && !wcscmp(UpperResolved, LowerResolved));
  BOOLEAN NestedRoots = UpperResolved && LowerResolved &&
                        (IsNestedBackingRoot(UpperResolved, LowerResolved) ||
                         IsNestedBackingRoot(LowerResolved, UpperResolved));
  free(UpperResolved);
  free(LowerResolved);
  if (RootError != ERROR_SUCCESS) {
    fprintf(stderr, "底层目录无法使用: %ls (错误码: %lu)\n", g_LowerRoot, RootError);
    return 1;
  }
  if (SameRoot) {
    fprintf(stderr, "顶层和底层不能使用同一个目录 (错误码: %lu)\n",
            (DWORD)ERROR_INVALID_PARAMETER);
    return 1;
  }

  if (NestedRoots) {
    fprintf(stderr, "顶层和底层目录不能相互嵌套 (错误码: %lu)\n",
            (DWORD)ERROR_INVALID_PARAMETER);
    return 1;
  }

  BOOLEAN UpperHasAcls = FALSE;
  if (!QueryVolumeFeatures(g_UpperRoot, &UpperHasAcls, &g_UpperHasStreams, &g_UpperHasEas) || !UpperHasAcls ||
      !QueryVolumeFeatures(g_LowerRoot, &g_LowerHasAcls, &g_LowerHasStreams, &g_LowerHasEas)) {
    fprintf(stderr, "Unable to determine volume ACL support, or upper lacks ACL support\n");
    return 1;
  }

  if (!LoadEaFunctions()) {
    fprintf(stderr, "Unable to load native file operations\n");
    return 1;
  }

  g_BatchLowerParents = DetectLowerParentBatch();

  if (EnablePosix) {
    DWORD Flags = 0;
    if (!QueryVolumeFlags(g_UpperRoot, &Flags) || !(Flags & 0x400u)) {
      /* FILE_SUPPORTS_POSIX_UNLINK_RENAME */
      fprintf(stderr, "--posix requires POSIX unlink/rename support on the upper volume\n");
      return 1;
    }
  }

  NTSTATUS R = FspFileSystemPreflight(OVL_DISK_DEVICE_NAME, MountPoint);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Preflight 失败: %08lX\n", R);
    return 1;
  }

  if (DebugLogFile) {
    HANDLE LogHandle = INVALID_HANDLE_VALUE;
    if (wcscmp(DebugLogFile, L"-") == 0)
      LogHandle = GetStdHandle(STD_ERROR_HANDLE);
    else
      LogHandle = CreateFileW(DebugLogFile, GENERIC_WRITE, FILE_SHARE_READ, 0,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);

    if (LogHandle != INVALID_HANDLE_VALUE && LogHandle != NULL) {
      FspDebugLogSetHandle(LogHandle);
    } else {
      fprintf(stderr, "无法打开日志文件: %ls (错误码: %lu)\n", DebugLogFile,
              GetLastError());
      return 1;
    }
  }

  g_StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!g_StopEvent) {
    fprintf(stderr, "无法创建停止事件: %lu\n", GetLastError());
    return 1;
  }
  g_StopCompleteEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!g_StopCompleteEvent) {
    fprintf(stderr, "无法创建卸载完成事件: %lu\n", GetLastError());
    CloseHandle(g_StopEvent);
    return 1;
  }
  InitializeCriticalSection(&g_CopyUpCs);

  /* WinFsp 卷参数 */
  FSP_FSCTL_VOLUME_PARAMS Vp;
  memset(&Vp, 0, sizeof Vp);
  Vp.Version = sizeof Vp;
  Vp.SectorSize = 512;
  Vp.SectorsPerAllocationUnit = 8; /* 4KB 分配单元 */
  Vp.MaxComponentLength = OVL_MAX_COMPONENT;
  GetSystemTimeAsFileTime((FILETIME *)&Vp.VolumeCreationTime);
  Vp.VolumeSerialNumber =
      (UINT32)(GetTickCount64() >> 8) ^ GetCurrentProcessId();
  Vp.FileInfoTimeout = InfoTimeout; /* 内核元数据缓存 */
  Vp.CaseSensitiveSearch = 0;
  Vp.CasePreservedNames = 1;
  Vp.UnicodeOnDisk = 1;
  Vp.PersistentAcls = 1;
  Vp.ReparsePoints = 1;
  Vp.ReparsePointsAccessCheck = 1;
  Vp.NamedStreams = g_UpperHasStreams;
  Vp.HardLinks = 0;
  Vp.ExtendedAttributes = g_UpperHasEas;
  Vp.ReadOnlyVolume = 0;
  Vp.PostCleanupWhenModifiedOnly = 1; /* 减少无用 Cleanup */
  Vp.PassQueryDirectoryPattern = 0;
  Vp.PassQueryDirectoryFileName = 1; /* 启用 GetDirInfoByName 快路径 */
  Vp.FlushAndPurgeOnCleanup = 0;
  Vp.DeviceControl = 0;
  Vp.UmFileContextIsUserContext2 = 1; /* 每打开实例一个描述符 */
  Vp.AllowOpenInKernelMode = 0;
  Vp.SupportsPosixUnlinkRename = EnablePosix;
  /* SetDelete must observe both extended requests and their cancellation. */
  Vp.PostDispositionWhenNecessaryOnly = !EnablePosix;
  wcscpy_s(Vp.FileSystemName,
           sizeof Vp.FileSystemName / sizeof Vp.FileSystemName[0], g_Label);

  static FSP_FILE_SYSTEM_INTERFACE Iface;
  memset(&Iface, 0, sizeof Iface);
  Iface.GetVolumeInfo = OvlGetVolumeInfo;
  Iface.SetVolumeLabel = OvlSetVolumeLabel;
  Iface.GetSecurityByName = OvlGetSecurityByName;
  Iface.ResolveReparsePoints = OvlResolveReparsePoints;
  Iface.GetReparsePoint = OvlGetReparsePoint;
  Iface.SetReparsePoint = OvlSetReparsePoint;
  Iface.DeleteReparsePoint = OvlDeleteReparsePoint;
  Iface.GetSecurity = OvlGetSecurity;
  Iface.SetSecurity = OvlSetSecurity;
  Iface.Create = OvlCreate;
  Iface.Open = OvlOpen;
  Iface.Overwrite = OvlOverwrite;
  Iface.CreateEx = OvlCreateEx;
  Iface.OverwriteEx = OvlOverwriteEx;
  Iface.GetEa = OvlGetEa;
  Iface.SetEa = OvlSetEa;
  Iface.Cleanup = OvlCleanup;
  Iface.Close = OvlClose;
  Iface.Read = OvlRead;
  Iface.Write = OvlWrite;
  Iface.Flush = OvlFlush;
  Iface.GetFileInfo = OvlGetFileInfo;
  Iface.GetStreamInfo = OvlGetStreamInfo;
  Iface.SetBasicInfo = OvlSetBasicInfo;
  Iface.SetFileSize = OvlSetFileSize;
  Iface.CanDelete = OvlCanDelete;
  Iface.SetDelete = OvlSetDelete;
  Iface.Rename = OvlRename;
  Iface.ReadDirectory = OvlReadDirectory;
  Iface.GetDirInfoByName = OvlGetDirInfoByName;
  Iface.DispatcherStopped = OvlDispatcherStopped;

  FSP_FILE_SYSTEM *FileSystem = NULL;
  int ExitCode = 1;
  if (!SetConsoleCtrlHandler(CtrlHandler, TRUE)) {
    fprintf(stderr, "无法注册控制台退出处理: %lu\n", GetLastError());
    goto Exit;
  }
  R = FspFileSystemCreate(OVL_DISK_DEVICE_NAME, &Vp, &Iface, &FileSystem);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Create 失败: %08lX\n", R);
    goto Exit;
  }
  if (DebugLog)
    FspFileSystemSetDebugLog(FileSystem, DebugLog);
  R = FspFileSystemSetMountPoint(FileSystem, MountPoint);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "挂载失败: %08lX\n", R);
    goto Exit;
  }
  g_MountRoot = NormalizeMountRoot(FspFileSystemMountPoint(FileSystem));
  CleanCopyStages();
  R = FspFileSystemStartDispatcher(FileSystem, Threads);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "启动分发器失败: %08lX\n", R);
    goto Exit;
  }

  printf(OVL_NAME " 已挂载: %ls (顶层: %ls, 底层: %ls)\n",
         FspFileSystemMountPoint(FileSystem), g_UpperRoot, g_LowerRoot);
  fflush(stdout);

  ExitCode = WaitForSingleObject(g_StopEvent, INFINITE) == WAIT_OBJECT_0 ? 0 : 1;

Exit:
  if (FileSystem) {
    FspFileSystemStopDispatcher(FileSystem);
    FspFileSystemDelete(FileSystem); /* Also removes the mount point, if any. */
  }
  SetConsoleCtrlHandler(CtrlHandler, FALSE);
  free(g_MountRoot);
  DeleteCriticalSection(&g_CopyUpCs);
  if (!ExitCode) {
    printf(OVL_NAME " 已卸载\n");
    fflush(stdout);
  }
  /* The console callback can still be using these events. Windows closes
     both process-owned handles on exit. */
  SetEvent(g_StopCompleteEvent);
  return ExitCode;
}
