/* Traffic Giant Recomp.exe: starts the launcher (tools\launcher.py) with the bundled Python, no
 * console window. Arguments are passed on. Built by tools/make_release.py. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <wchar.h>

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR args, int show) {
    (void)inst; (void)prev; (void)show;
    wchar_t dir[MAX_PATH], py[MAX_PATH], script[MAX_PATH], cmd[4 * MAX_PATH];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return 1;
    wchar_t *s = wcsrchr(dir, L'\\');
    if (s) *s = 0;
    swprintf(py, MAX_PATH, L"%ls\\python\\pythonw.exe", dir);
    swprintf(script, MAX_PATH, L"%ls\\tools\\launcher.py", dir);
    if (GetFileAttributesW(py) == INVALID_FILE_ATTRIBUTES &&   /* no bundled Python: the installed one */
        !SearchPathW(NULL, L"pythonw.exe", NULL, MAX_PATH, py, NULL))
        py[0] = 0;
    if (!py[0] || GetFileAttributesW(script) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(NULL, L"Python (pythonw.exe) or tools\\launcher.py was not found.\n"
                          L"Unpack the whole download again, or install Python 3.", L"Traffic Giant Recomp", MB_ICONERROR);
        return 1;
    }
    swprintf(cmd, 4 * MAX_PATH, L"\"%ls\" \"%ls\" %ls", py, script, args ? args : L"");
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(py, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        wchar_t m[256];
        swprintf(m, 256, L"Could not start the launcher (error %lu).", GetLastError());
        MessageBoxW(NULL, m, L"Traffic Giant Recomp", MB_ICONERROR);
        return 1;
    }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return 0;
}
