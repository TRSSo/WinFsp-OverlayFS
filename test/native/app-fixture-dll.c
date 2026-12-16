#include <windows.h>

__declspec(dllexport) DWORD FixtureDllToken(void) {
#ifdef FIXTURE_UPDATED_DLL
    return 0x64776173;
#else
    return 0x64776172;
#endif
}
