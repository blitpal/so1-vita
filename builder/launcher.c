/* SO1 Vita Builder.exe: starts app\app.py with the Python in the same folder. Built by builder/package.py. */
#include <windows.h>
#include <wchar.h>

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR args, int show) {
    static wchar_t dir[32768], cmd[70000];
    (void)inst; (void)prev; (void)args; (void)show;
    GetModuleFileNameW(NULL, dir, 32768);
    wchar_t *end = wcsrchr(dir, L'\\');
    if (end) *end = 0;
    _snwprintf(cmd, 70000, L"\"%ls\\python\\pythonw.exe\" \"%ls\\app\\app.py\"", dir, dir);
    STARTUPINFOW si = { sizeof si };
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, dir, &si, &pi)) {
        MessageBoxW(NULL, L"Some files of the app are missing.\nUnpack the whole .zip file to a folder and start it from there.", L"SO1 Vita Builder", MB_ICONERROR);
        return 1;
    }
    return 0;
}
