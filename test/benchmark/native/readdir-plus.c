/* Controlled WinFsp FUSE3 mount. Both arms pass the same stat records to
   the filler; their only behavioral difference is capability negotiation. */
#include <windows.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <fuse.h>

enum { EntryCount = 100000, ModeDir = 0040000, ModeFile = 0100000 };
static int EnablePlus;
static volatile LONG ListingCalls, PlusRequests, ChildGetattrs;
static const char EntrySuffix[] = "-abcdefghijklmnopqrstuvwxyz.dat";
static const char EntryPrefix[] = "/entries/entry-";

static void DirStat(struct fuse_stat *St) {
  memset(St, 0, sizeof *St);
  St->st_mode = ModeDir | 0555;
  St->st_nlink = 2;
}

static void FileStat(struct fuse_stat *St, fuse_off_t Size, unsigned Ino) {
  memset(St, 0, sizeof *St);
  St->st_mode = ModeFile | 0444;
  St->st_nlink = 1;
  St->st_size = Size;
  St->st_ino = Ino;
}

static int Metrics(char *Buffer, size_t Capacity) {
  return sprintf_s(Buffer, Capacity, "%ld,%ld,%ld\n",
    InterlockedCompareExchange(&ListingCalls, 0, 0),
    InterlockedCompareExchange(&PlusRequests, 0, 0),
    InterlockedCompareExchange(&ChildGetattrs, 0, 0));
}

static int GetAttr(const char *Path, struct fuse_stat *St, struct fuse_file_info *Fi) {
  (void)Fi;
  if (!strcmp(Path, "/") || !strcmp(Path, "/entries")) {
    DirStat(St);
    return 0;
  }
  if (!strcmp(Path, "/ready.txt")) {
    FileStat(St, 0, 3);
    return 0;
  }
  if (!strcmp(Path, "/metrics.txt")) {
    char Data[128];
    int Len = Metrics(Data, sizeof Data);
    if (Len < 0) return -EIO;
    FileStat(St, Len, 4);
    return 0;
  }
  if (strncmp(Path, EntryPrefix, sizeof EntryPrefix - 1))
    return -ENOENT;
  const char *P = Path + sizeof EntryPrefix - 1;
  unsigned Id = 0;
  for (unsigned I = 0; I < 6; ++I) {
    if (*P < '0' || *P > '9')
      return -ENOENT;
    Id = Id * 10 + (unsigned)(*P++ - '0');
  }
  if (Id >= EntryCount || strcmp(P, EntrySuffix))
    return -ENOENT;
  InterlockedIncrement(&ChildGetattrs);
  FileStat(St, 31 + Id % 127, Id + 5);
  return 0;
}

static int Open(const char *Path, struct fuse_file_info *Fi) {
  (void)Fi;
  return strcmp(Path, "/metrics.txt") && strcmp(Path, "/ready.txt") ? -ENOENT : 0;
}

static int Read(const char *Path, char *Out, size_t Size, fuse_off_t Offset, struct fuse_file_info *Fi) {
  (void)Fi;
  char Data[128];
  if (strcmp(Path, "/metrics.txt")) return -ENOENT;
  int Len = Metrics(Data, sizeof Data);
  if (Len < 0 || Offset < 0) return -EIO;
  if (Offset >= Len) return 0;
  size_t Bytes = (size_t)(Len - Offset);
  if (Bytes > Size) Bytes = Size;
  memcpy(Out, Data + Offset, Bytes);
  return (int)Bytes;
}

static int StatFs(const char *Path, struct fuse_statvfs *St) {
  (void)Path;
  memset(St, 0, sizeof *St);
  St->f_bsize = St->f_frsize = 4096;
  St->f_blocks = 4096;
  St->f_files = EntryCount + 4;
  St->f_namemax = 255;
  return 0;
}

static int ReadDir(const char *Path, void *Context, fuse_fill_dir_t Fill, fuse_off_t Offset,
                   struct fuse_file_info *Fi, enum fuse_readdir_flags Flags) {
  (void)Fi;
  if (Offset < 0) return -EINVAL;
  struct fuse_stat St;
  if (!strcmp(Path, "/")) {
    if (Offset == 0) {
      DirStat(&St);
      Fill(Context, "entries", &St, 1, FUSE_FILL_DIR_PLUS);
    }
    return 0;
  }
  if (strcmp(Path, "/entries")) return -ENOENT;
  InterlockedIncrement(&ListingCalls);
  if (Flags & FUSE_READDIR_PLUS)
    InterlockedIncrement(&PlusRequests);

  for (fuse_off_t I = Offset; I < EntryCount + 2; ++I) {
    char Name[64];
    const char *Output = Name;
    if (I < 2) {
      Output = I ? ".." : ".";
      DirStat(&St);
    } else {
      unsigned Id = (unsigned)(I - 2);
      if (sprintf_s(Name, sizeof Name, "entry-%06u%s", Id, EntrySuffix) < 0)
        return -EIO;
      FileStat(&St, 31 + Id % 127, Id + 5);
    }
    if (Fill(Context, Output, &St, I + 1, FUSE_FILL_DIR_PLUS))
      break;
  }
  return 0;
}

static void *Init(struct fuse_conn_info *Conn, struct fuse_config *Config) {
  (void)Config;
  if (EnablePlus)
    Conn->want |= Conn->capable & FUSE_CAP_READDIRPLUS;
  return NULL;
}

int main(int Argc, char **Argv) {
  if (Argc != 3 || (strcmp(Argv[1], "baseline") && strcmp(Argv[1], "plus")))
    return 2;
  EnablePlus = !strcmp(Argv[1], "plus");
  struct fuse_operations Ops = {0};
  Ops.init = Init;
  Ops.getattr = GetAttr;
  Ops.open = Open;
  Ops.read = Read;
  Ops.readdir = ReadDir;
  Ops.statfs = StatFs;
  char *FuseArgs[] = {Argv[0], "-f", Argv[2], NULL};
  return fuse_main(3, FuseArgs, &Ops, NULL);
}
