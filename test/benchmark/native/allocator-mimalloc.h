/* Only allocations in the copied OverlayFS translation unit. */
#include <stdlib.h>
#include <mimalloc.h>
#define malloc mi_malloc
#define calloc mi_calloc
#define realloc mi_realloc
#define free mi_free
