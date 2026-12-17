/* Compare the span formatter to the previous path spelling on both buffers. */
static BOOL TestMarkerSpan(PCWSTR Root, PCWSTR Source, SIZE_T Length, BOOL ExpectHeap) {
  WCHAR Short[512], Expected[2048], Rel[1024];
  if (Length >= ARRAYSIZE(Rel))
    return FALSE;
  memcpy(Rel, Source, Length * sizeof(WCHAR));
  Rel[Length] = 0;

  PCWSTR Slash = wcsrchr(Rel, L'\\');
  SIZE_T Parent = Slash ? Slash - Rel : 0;
  PCWSTR Leaf = Slash ? Slash + 1 : Rel;
  SIZE_T RootLength = wcslen(Root);
  SIZE_T Skip = Parent && Root[RootLength - 1] == L'\\' && Rel[0] == L'\\';
  wcscpy_s(Expected, ARRAYSIZE(Expected), Root);
  wcsncat_s(Expected, ARRAYSIZE(Expected), Rel + Skip, Parent - Skip);
  if (Expected[wcslen(Expected) - 1] != L'\\')
    wcscat_s(Expected, ARRAYSIZE(Expected), L"\\");
  wcscat_s(Expected, ARRAYSIZE(Expected), WHITEOUT_DIR L"\\");
  wcscat_s(Expected, ARRAYSIZE(Expected), Leaf);

  g_UpperRoot = (PWSTR)Root; /* String-only test, no backing operations. */
  PWSTR Path = FormatWhiteoutPath(Source, Length, Short, ARRAYSIZE(Short));
  PWSTR Owned = WhiteoutPathOf(Rel);
  BOOL Good = Path && Owned && (Path != Short) == ExpectHeap &&
              !wcscmp(Path, Expected) && !wcscmp(Owned, Expected);
  if (Path != Short)
    free(Path);
  free(Owned);
  g_UpperRoot = NULL;
  return Good;
}

static int TestWhiteoutPathLayout(void) {
  static PCWSTR Roots[] = {L"\\\\?\\C:\\", L"\\\\?\\C:\\upper", L"\\\\?\\UNC\\server\\share\\"};
  static PCWSTR Paths[] = {L"leaf", L"\\leaf", L"\\Dir\\leaf", L"\\Étage\\目录\\Mixed.TXT"};
  for (unsigned i = 0; i < ARRAYSIZE(Roots); ++i) {
    for (unsigned j = 0; j < ARRAYSIZE(Paths); ++j)
      if (!TestMarkerSpan(Roots[i], Paths[j], wcslen(Paths[j]), FALSE))
        return 1;
    PCWSTR Prefix = L"\\a\\b\\c\\remaining.txt";
    if (!TestMarkerSpan(Roots[i], Prefix, wcslen(L"\\a\\b\\c"), FALSE))
      return 2;
  }
  WCHAR Long[768];
  for (unsigned i = 0; i < ARRAYSIZE(Long) - 1; ++i)
    Long[i] = i % 90 ? L'x' : L'\\';
  Long[ARRAYSIZE(Long) - 1] = 0;
  return TestMarkerSpan(Roots[0], Long, wcslen(Long), TRUE) ? 0 : 3;
}
