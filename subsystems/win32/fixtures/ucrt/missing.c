/* Imports from an API set the loader's table does not hold: the load must
 * fail, naming it (docs/userland/WIN32.md, "API sets"). */
#include <windows.h>

__declspec(dllimport) void *__cdecl malloc(unsigned int size);

void WINAPI start(void) {
    ExitProcess(malloc(1) != 0 ? 0u : 1u);
}
