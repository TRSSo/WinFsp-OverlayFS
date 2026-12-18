/* WinFsp creates its worker threads, so initialize their heaps on first use. */
#include <stdlib.h>
#include <rpmalloc.h>

static __declspec(thread) int BenchRpmReady;

static void BenchRpmInit(void) {
  if (!BenchRpmReady) {
    rpmalloc_thread_initialize();
    BenchRpmReady = 1;
  }
}

static void *BenchRpmMalloc(size_t Size) {
  BenchRpmInit();
  return rpmalloc(Size);
}

static void *BenchRpmCalloc(size_t Count, size_t Size) {
  BenchRpmInit();
  return rpcalloc(Count, Size);
}

static void *BenchRpmRealloc(void *Data, size_t Size) {
  BenchRpmInit();
  return rprealloc(Data, Size);
}

/* Free can be called on a different thread from the allocating thread. */
#define malloc BenchRpmMalloc
#define calloc BenchRpmCalloc
#define realloc BenchRpmRealloc
#define free rpfree
