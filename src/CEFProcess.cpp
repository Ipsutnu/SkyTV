#include "include/cef_app.h"
#include <TlHelp32.h>

namespace
{
    HANDLE OpenParent()
    {
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return nullptr;
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        DWORD parentId{};
        for (BOOL found = Process32FirstW(snapshot, &entry); found; found = Process32NextW(snapshot, &entry)) {
            if (entry.th32ProcessID == GetCurrentProcessId()) {
                parentId = entry.th32ParentProcessID;
                break;
            }
        }
        CloseHandle(snapshot);
        if (!parentId) return nullptr;
        const HANDLE parent = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parentId);
        if (!parent) return nullptr;
        FILETIME parentCreated{}, childCreated{}, exited{}, kernel{}, user{};
        if (GetProcessTimes(parent, &parentCreated, &exited, &kernel, &user) &&
            GetProcessTimes(GetCurrentProcess(), &childCreated, &exited, &kernel, &user) &&
            CompareFileTime(&parentCreated, &childCreated) <= 0) return parent;
        CloseHandle(parent);
        return nullptr;
    }

    DWORD WINAPI WatchParent(void* parent)
    {
        const auto result = WaitForSingleObject(parent, INFINITE);
        CloseHandle(parent);
        if (result == WAIT_OBJECT_0) TerminateProcess(GetCurrentProcess(), 0);
        return 0;
    }
}

int APIENTRY wWinMain(HINSTANCE instance, HINSTANCE, wchar_t*, int)
{
    const auto parent = OpenParent();
    if (!parent) return 0;
    const auto watcher = CreateThread(nullptr, 0, WatchParent, parent, 0, nullptr);
    if (!watcher) {
        CloseHandle(parent);
        return 1;
    }
    CloseHandle(watcher);
    return CefExecuteProcess(CefMainArgs(instance), nullptr, nullptr);
}
