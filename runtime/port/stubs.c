/* Not ported yet (stage 7 of docs/PORTING.md): video. Each stand-in stops the
 * game with its name, so a test run shows the next thing to port. Replaced piece by piece. */
#include "port.h"

#define TODO(what) do { CPU *c_ = rt_cpu(); rt_trap(c_, RD32(c_->esp), "not ported yet: " what); } while (0)

void HLE(comdlg32, GetOpenFileNameA) { HLE_RET(0, 1); }   /* the game has its own file screens */
void HLE(comdlg32, GetSaveFileNameA) { HLE_RET(0, 1); }


/* ole32, advapi32: what the game asks of them */
#define RET(v, n) do { HLE_RET((v), (n)); return; } while (0)
PAPI(CoInitialize) { RET(0, 1); }
PAPI(CoUninitialize) { RET(0, 0); }
PAPI(RegOpenKeyExA) { RET(2, 5); }
PAPI(RegOpenKeyA) { RET(2, 3); }
PAPI(RegCreateKeyExA) { RET(2, 9); }
PAPI(RegQueryValueExA) { RET(2, 6); }
PAPI(RegSetValueExA) { RET(2, 6); }
PAPI(RegCloseKey) { RET(0, 1); }
PAPI(RegDeleteKeyA) { RET(2, 2); }
PAPI(RegDeleteValueA) { RET(2, 2); }
PAPI(GetUserNameA) { if (ARG(0) && ARG(1)) { snprintf((char *)G2H(ARG(0)), RD32(ARG(1)), "Player"); WR32(ARG(1), 7); } RET(1, 2); }
PAPI(InitCommonControls) { RET(0, 0); }
const PortApi port_misc[] = {
    PENT(CoInitialize), PENT(CoUninitialize), PENT(RegOpenKeyExA), PENT(RegOpenKeyA), PENT(RegCreateKeyExA),
    PENT(RegQueryValueExA), PENT(RegSetValueExA), PENT(RegCloseKey), PENT(RegDeleteKeyA), PENT(RegDeleteValueA),
    PENT(GetUserNameA), PENT(InitCommonControls), {NULL, NULL}
};
