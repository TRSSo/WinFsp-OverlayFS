/* ------------------------------------------------------------------ */
/* 全局状态                                                           */
/* ------------------------------------------------------------------ */

static PWSTR g_UpperRoot;
static PWSTR g_LowerRoot;
static PWSTR g_MountRoot;
static WCHAR g_Label[ARRAYSIZE(((FSP_FSCTL_VOLUME_INFO *)0)->VolumeLabel) + 1] = L"OverlayFS";
static SRWLOCK g_LabelLock = SRWLOCK_INIT;
static UINT64 g_AllocUnit = ALLOC_UNIT;
static HANDLE g_StopEvent;
static BOOLEAN g_LowerHasAcls, g_LowerHasStreams, g_UpperHasStreams, g_LowerHasEas, g_UpperHasEas;
typedef NTSTATUS (NTAPI *OVL_QUERY_EA)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                       BOOLEAN, PVOID, ULONG, PULONG, BOOLEAN);
typedef NTSTATUS (NTAPI *OVL_SET_EA)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
static OVL_QUERY_EA g_QueryEa;
static OVL_SET_EA g_SetEa;
typedef NTSTATUS (NTAPI *OVL_QUERY_INFO)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                         FILE_INFORMATION_CLASS);
static OVL_QUERY_INFO g_QueryInfo;
typedef struct {
  LARGE_INTEGER CreationTime, LastAccessTime, LastWriteTime, ChangeTime;
  ULONG Attributes;
} OVL_BASIC_ATTRIBUTES;
typedef NTSTATUS (NTAPI *OVL_QUERY_NAMED_ATTRS)(POBJECT_ATTRIBUTES, OVL_BASIC_ATTRIBUTES *);
static OVL_QUERY_NAMED_ATTRS g_QueryNamedAttributes;
static BOOLEAN g_BatchLowerParents, g_BatchUpperParents, g_LazyWriteCopyUp;
typedef NTSTATUS (NTAPI *OVL_QUERY_DIRECTORY)(HANDLE, HANDLE, PVOID, PVOID,
    PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);
static OVL_QUERY_DIRECTORY g_QueryDirectory;
typedef NTSTATUS (NTAPI *OVL_NT_CREATE)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
                                        PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG,
                                        ULONG, ULONG, ULONG, PVOID, ULONG);
static OVL_NT_CREATE g_NtCreate;
typedef WCHAR (NTAPI *OVL_UPCASE_CHAR)(WCHAR);
static OVL_UPCASE_CHAR g_UpcaseChar;
#define OVL_SEC (OWNER_SECURITY_INFORMATION | GROUP_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION)
#define OVL_SHARE (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)
static CRITICAL_SECTION g_CopyUpCs;
static volatile LONG g_CopyStageSequence;

typedef struct _OVL_COPYUP {
  struct _OVL_COPYUP *Next;
  PWSTR Path;
  HANDLE Event;
  NTSTATUS Status;
  LONG Refs;
} OVL_COPYUP;
static OVL_COPYUP *g_CopyUps;
static volatile LONG g_DirectoryUnlinkEpoch;

/* 每次打开实例一个描述符 (UmFileContextIsUserContext2) */
typedef struct _OVL_DESC {
  HANDLE Handle;   /* 底层 NTFS 句柄 */
  PWSTR RelName;   /* 卷内相对名, 如 L"\\dir\\file", 根为 L"" */
  PWSTR UpperPath; /* upper 层全路径(即使尚不存在) */
  PWSTR LowerPath; /* 来源 lower 层全路径, 可空 */
  PVOID DirBuffer; /* ReadDirectory 缓存 */
  BOOLEAN IsDirectory;
  BOOLEAN UpperExists;
  DWORD LowerAttributes;
  BOOLEAN IsLink;
  BOOLEAN IsStream;
  BOOLEAN StreamOnDirectory;
  BOOLEAN WriteThrough;
  BOOLEAN PendingOverwrite;
  BOOLEAN LazyWrite; /* An eligible write-only open, even after materialization. */
  SRWLOCK LazyWriteLock;
  HANDLE RetainedLower; /* Keep racing queries on the previous handle valid. */
  UINT8 PosixDisposition;
  UINT32 GrantedAccess;
  HANDLE PosixDeleteHandle;
  HANDLE PendingRenameDirectory;
  LONG DirectoryEpoch;
} OVL_DESC;

