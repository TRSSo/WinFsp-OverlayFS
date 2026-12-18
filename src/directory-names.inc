/* ------------------------------------------------------------------ */
/* 名字哈希集合 (目录合并去重)                                        */
/* ------------------------------------------------------------------ */

typedef struct _NAMESET_BLOCK {
  struct _NAMESET_BLOCK *Next;
  SIZE_T Used, Capacity;
  WCHAR Text[1];
} NAMESET_BLOCK;

typedef struct _NAMESET {
  PWSTR *Items;
  ULONG Count, Capacity;
  NAMESET_BLOCK *Blocks;
  SIZE_T InlineUsed;
  WCHAR InlineText[256];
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
  Set->Blocks = NULL;
  Set->InlineUsed = 0;
  Set->Items = calloc(Cap, sizeof(PWSTR));
  return Set->Items != 0;
}

/* 释放名称哈希集合占用的内存 */
static VOID NameSetFree(NAMESET *Set) {
  NAMESET_BLOCK *Block = Set->Blocks;
  while (Block) {
    NAMESET_BLOCK *Next = Block->Next;
    free(Block);
    Block = Next;
  }
  free(Set->Items);
}

/* The names live only while this directory snapshot is being assembled.
   Keep small sets inline and copy larger sets into stable, shared blocks. */
enum { NameHashChars = sizeof(ULONG) / sizeof(WCHAR) };
C_ASSERT(sizeof(ULONG) % sizeof(WCHAR) == 0);

/* Arena keys carry their cached FNV hash in front of the UTF-16 name.
   The arena is WCHAR-aligned, so read/write the hash with memcpy. */
static ULONG StoredDirectoryHash(PCWSTR Name) {
  ULONG Hash;
  memcpy(&Hash, Name - NameHashChars, sizeof Hash);
  return Hash;
}

static PWSTR NameSetStore(NAMESET *Set, PCWSTR Name, ULONG Hash) {
  SIZE_T Chars = wcslen(Name) + 1 + NameHashChars;
  PWSTR Stored;
  if (Chars <= ARRAYSIZE(Set->InlineText) - Set->InlineUsed) {
    Stored = Set->InlineText + Set->InlineUsed;
    Set->InlineUsed += Chars;
  } else {
    NAMESET_BLOCK *Block = Set->Blocks;
    if (!Block || Chars > Block->Capacity - Block->Used) {
      SIZE_T Capacity = Chars > 4096 ? Chars : 4096;
      Block = malloc(FIELD_OFFSET(NAMESET_BLOCK, Text) + Capacity * sizeof(WCHAR));
      if (!Block)
        return NULL;
      Block->Next = Set->Blocks;
      Block->Used = 0;
      Block->Capacity = Capacity;
      Set->Blocks = Block;
    }
    Stored = Block->Text + Block->Used;
    Block->Used += Chars;
  }
  memcpy(Stored, &Hash, sizeof Hash);
  Stored += NameHashChars;
  memcpy(Stored, Name, (Chars - NameHashChars) * sizeof(WCHAR));
  return Stored;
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
      ULONG j = StoredDirectoryHash(e) & (NewCap - 1);
      while (New[j])
        j = (j + 1) & (NewCap - 1);
      New[j] = e;
    }
    free(Set->Items);
    Set->Items = New;
    Set->Capacity = NewCap;
  }
  ULONG Hash = NameHash(Name);
  ULONG i = Hash & (Set->Capacity - 1);
  for (;;) {
    PWSTR e = Set->Items[i];
    if (!e) {
      PWSTR Dup = NameSetStore(Set, Name, Hash);
      if (!Dup)
        return -1;
      Set->Items[i] = Dup;
      Set->Count++;
      return 0;
    }
    if (StoredDirectoryHash(e) == Hash && SameDirectoryName(e, Name))
      return 1;
    i = (i + 1) & (Set->Capacity - 1);
  }
}

