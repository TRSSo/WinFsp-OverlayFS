/* ------------------------------------------------------------------ */
/* 名字哈希集合 (目录合并去重)                                        */
/* ------------------------------------------------------------------ */

typedef struct _NAMESET {
  PWSTR *Items;
  ULONG Count, Capacity;
} NAMESET;

/* Hash and equality must use exactly the same Windows uppercase mapping.
   Do not normalize names: combining characters are part of the filename. */
static WCHAR FoldDirectoryChar(WCHAR C) {
  if (C < 0x80)
    return C >= L'a' && C <= L'z' ? (WCHAR)(C - (L'a' - L'A')) : C;
  return g_UpcaseChar(C);
}

static ULONG NameHash(PCWSTR Name) {
  ULONG Hash = 2166136261u;
  for (; *Name; ++Name)
    Hash = (Hash ^ (USHORT)FoldDirectoryChar(*Name)) * 16777619u;
  return Hash;
}

static BOOLEAN SameDirectoryName(PCWSTR A, PCWSTR B) {
  for (; *A && *B; ++A, ++B)
    if (*A != *B && FoldDirectoryChar(*A) != FoldDirectoryChar(*B))
      return FALSE;
  return *A == *B;
}

/* 初始化名称哈希集合 (用于目录合并去重) */
static BOOLEAN NameSetInit(NAMESET *Set, ULONG Cap) {
  Set->Count = 0;
  Set->Capacity = Cap;
  Set->Items = calloc(Cap, sizeof(PWSTR));
  return Set->Items != 0;
}

/* 释放名称哈希集合占用的内存 */
static VOID NameSetFree(NAMESET *Set) {
  for (ULONG i = 0; i < Set->Capacity; i++)
    free(Set->Items[i]);
  free(Set->Items);
}

/* 向哈希集合中插入名称，返回 0 表示成功，1 表示已存在，-1 表示内存分配失败 */
static char NameSetInsert(NAMESET *Set, PCWSTR Name) {
  if ((Set->Count + 1) * 10 >= Set->Capacity * 7) {
    ULONG NewCap = Set->Capacity * 2;
    PWSTR *New = calloc(NewCap, sizeof(PWSTR));
    if (!New)
      return -1;
    for (ULONG i = 0; i < Set->Capacity; i++) {
      PWSTR e = Set->Items[i];
      if (!e)
        continue;
      ULONG j = NameHash(e) & (NewCap - 1);
      while (New[j])
        j = (j + 1) & (NewCap - 1);
      New[j] = e;
    }
    free(Set->Items);
    Set->Items = New;
    Set->Capacity = NewCap;
  }
  ULONG i = NameHash(Name) & (Set->Capacity - 1);
  for (;;) {
    PWSTR e = Set->Items[i];
    if (!e) {
      PWSTR Dup = StrDup(Name);
      if (!Dup)
        return -1;
      Set->Items[i] = Dup;
      Set->Count++;
      return 0;
    }
    if (SameDirectoryName(e, Name))
      return 1;
    i = (i + 1) & (Set->Capacity - 1);
  }
}

