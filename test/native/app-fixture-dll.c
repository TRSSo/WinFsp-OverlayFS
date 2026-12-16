#include <windows.h>

__declspec(dllexport) DWORD FixtureDllToken(void) {
    return 0x64776172; /* "dwar" */
}
