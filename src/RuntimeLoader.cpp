#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <string>
#include <iostream>
#include <fstream>
#include <Json.hpp>
#include <format>

static const char* TARGET_EXE = "bedrock_server.exe";

// todo: fix to read from launcher config
static const char* DLL_TO_INJECT = "C:\\Users\\blake\\AppData\\Local\\Packages\\Microsoft.MinecraftUWP_8wekyb3d8bbwe\\LocalState\\games\\com.mojang\\amethyst\\mods\\Amethyst-Runtime@0.0.0-dev\\Amethyst-Runtime.dll";
static const char* REMOTE_INIT_NAME = "ServerInit";

struct RemoteArgs {
    DWORD threadId;
    ULONG_PTR threadHandleValue;
};

static void print_err(const char* ctx) {
    std::cerr << ctx << " failed; GetLastError=" << GetLastError() << "\n";
}

static std::string fullpath(const char* p) {
    char buf[MAX_PATH];
    DWORD r = GetFullPathNameA(p, MAX_PATH, buf, NULL);
    return (r && r < MAX_PATH) ? std::string(buf) : std::string(p);
}

static HMODULE load_local_no_init(const char* path) {
    return LoadLibraryExA(path, NULL, DONT_RESOLVE_DLL_REFERENCES);
}

static uintptr_t find_remote_module_base(DWORD pid, const char* modulename, int attempts = 20, int sleep_ms = 50) {
    for (int i = 0; i < attempts; ++i) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap != INVALID_HANDLE_VALUE) {
            MODULEENTRY32 me;
            me.dwSize = sizeof(me);
            if (Module32First(snap, &me)) {
                do {
                    if (_stricmp(me.szModule, modulename) == 0 || _stricmp(me.szExePath, modulename) == 0) {
                        uintptr_t base = (uintptr_t)me.modBaseAddr;
                        CloseHandle(snap);
                        return base;
                    }
                } while (Module32Next(snap, &me));
            }
            CloseHandle(snap);
        }
        Sleep(sleep_ms);
    }
    return 0;
}

static bool inject_via_loadlibrary(HANDLE hProcess, const std::string& absDll, uintptr_t& outRemoteBase) {
    SIZE_T len = absDll.size() + 1;
    LPVOID remoteStr = VirtualAllocEx(hProcess, NULL, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteStr) { print_err("VirtualAllocEx"); return false; }
    SIZE_T written = 0;
    if (!WriteProcessMemory(hProcess, remoteStr, absDll.c_str(), len, &written) || written != len) {
        print_err("WriteProcessMemory");
        VirtualFreeEx(hProcess, remoteStr, 0, MEM_RELEASE);
        return false;
    }

    HMODULE hKernel = GetModuleHandleA("kernel32.dll");
    FARPROC pLoadLibraryA = hKernel ? GetProcAddress(hKernel, "LoadLibraryA") : NULL;
    if (!pLoadLibraryA) { print_err("GetProcAddress(LoadLibraryA)"); VirtualFreeEx(hProcess, remoteStr, 0, MEM_RELEASE); return false; }

    HANDLE hThread = CreateRemoteThread(hProcess, NULL, 0,
                                        (LPTHREAD_START_ROUTINE)pLoadLibraryA,
                                        remoteStr, 0, NULL);
    if (!hThread) {
        print_err("CreateRemoteThread(LoadLibraryA)");
        VirtualFreeEx(hProcess, remoteStr, 0, MEM_RELEASE);
        return false;
    }

    WaitForSingleObject(hThread, INFINITE);
    CloseHandle(hThread);

    // wait for module to appear in remote module list and return base
    size_t pos = absDll.find_last_of("\\/");
    const char* mname = (pos == std::string::npos) ? absDll.c_str() : absDll.c_str() + pos + 1;
    uintptr_t base = find_remote_module_base(GetProcessId(hProcess), mname);
    VirtualFreeEx(hProcess, remoteStr, 0, MEM_RELEASE);
    if (!base) std::cerr << "Injected but remote module not found in snapshot\n";
    outRemoteBase = base;
    return base != 0;
}

int main() {
    std::ifstream launcherFile = std::ifstream("amethyst/launcher_config.json");
    if (!launcherFile.is_open()) {
        std::cerr << "[Amethyst-Loader] Could not open amethyst/launcher_config.json\n";
        return 1;
    }

    nlohmann::json launcherConfig;
    try {
        launcherFile >> launcherConfig;
    } catch (const std::exception& e) {
        std::cerr << "[Amethyst-Loader] Failed to parse amethyst/launcher_config.json: " << e.what() << "\n";
        return 1;
    }

    std::string runtimeName;

    if (launcherConfig.contains("runtime")) {
        runtimeName = launcherConfig["runtime"];
    } else {
        std::cerr << "Key 'runtime' not found in the JSON file." << std::endl;
        return -1;
    }

    std::size_t pos = runtimeName.find('@');
    std::string dllName;

    if (pos != std::string::npos) {
        dllName = runtimeName.substr(0, pos);
    } else {
        std::cerr << std::format("{} is not a valid runtime name, no versioning found!", runtimeName) << std::endl;
    }

    std::string runtimeDll = std::format("amethyst/mods/{}/{}.dll", runtimeName, dllName);
    // std::string absDll = fullpath(runtimeDll.c_str());
    std::string absDll = fullpath(DLL_TO_INJECT);

    // std::string absDll = fullpath(DLL_TO_INJECT);
    std::cout << "[Amethyst-Loader] Injecting (Hardcoded path): " << absDll << "\n";

    SetHandleInformation(GetStdHandle(STD_OUTPUT_HANDLE), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetHandleInformation(GetStdHandle(STD_ERROR_HANDLE),  HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetHandleInformation(GetStdHandle(STD_INPUT_HANDLE),  HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    STARTUPINFOA si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError  = GetStdHandle(STD_ERROR_HANDLE);

    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessA(
        TARGET_EXE,
        NULL,
        NULL,
        NULL,
        TRUE, // inherit handles
        CREATE_SUSPENDED,
        NULL,
        NULL,
        &si,
        &pi
    );
    if (!ok) { 
        print_err("CreateProcess"); 
        return 1; 
    }

    HANDLE hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, sizeof(DWORD), "BDS_MainThreadId_Mapping_v1");
    if (!hMap) { 
        print_err("CreateFileMapping"); 
        TerminateProcess(pi.hProcess, 1); 
        return 1; 
    }

    void* view = MapViewOfFile(hMap, FILE_MAP_WRITE, 0, 0, sizeof(DWORD));
    if (!view) { 
        print_err("MapViewOfFile"); 
        CloseHandle(hMap); 
        TerminateProcess(pi.hProcess,1); 
        return 1; 
    }

    DWORD mainTid = pi.dwThreadId;
    memcpy(view, &mainTid, sizeof(DWORD));
    UnmapViewOfFile(view);

    uintptr_t remoteBase = 0;
    if (!inject_via_loadlibrary(pi.hProcess, absDll, remoteBase)) {
        std::cerr << "DLL injection failed\n"; 
        CloseHandle(hMap); 
        TerminateProcess(pi.hProcess,1); 
        return 1;
    }

    HMODULE local = load_local_no_init(absDll.c_str());
    if (!local) { 
        print_err("LoadLibraryEx"); 
        CloseHandle(hMap); 
        TerminateProcess(pi.hProcess,1); 
        return 1; 
    }

    FARPROC localInit = GetProcAddress(local, REMOTE_INIT_NAME);
    if (!localInit) { 
        std::cerr << "Local GetProcAddress(\"" << REMOTE_INIT_NAME << "\") failed\n"; 
        FreeLibrary(local); 
        CloseHandle(hMap); 
        TerminateProcess(pi.hProcess,1); 
        return 1; 
    }

    uintptr_t localBase = (uintptr_t)local;
    uintptr_t localAddr = (uintptr_t)localInit;
    uintptr_t offset = localAddr - localBase;
    uintptr_t remoteInit = remoteBase + offset;

    HANDLE remoteDup = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), pi.hThread, pi.hProcess, &remoteDup, 0, FALSE, DUPLICATE_SAME_ACCESS)) {
        print_err("DuplicateHandle");
        FreeLibrary(local); CloseHandle(hMap); TerminateProcess(pi.hProcess,1); return 1;
    }

    RemoteArgs args;
    args.threadId = mainTid;
    args.threadHandleValue = (ULONG_PTR)remoteDup;

    LPVOID remoteArgsMem = VirtualAllocEx(pi.hProcess, NULL, sizeof(args), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remoteArgsMem) { 
        print_err("VirtualAllocEx(remoteArgs)"); 
        CloseHandle(remoteDup); 
        FreeLibrary(local); 
        CloseHandle(hMap); 
        TerminateProcess(pi.hProcess,1); 
        return 1; 
    }
    SIZE_T wrote = 0;

    if (!WriteProcessMemory(pi.hProcess, remoteArgsMem, &args, sizeof(args), &wrote) || wrote != sizeof(args)) {
        print_err("WriteProcessMemory(remoteArgs)");
        VirtualFreeEx(pi.hProcess, remoteArgsMem, 0, MEM_RELEASE);
        CloseHandle(remoteDup); 
        FreeLibrary(local); 
        CloseHandle(hMap); 
        TerminateProcess(pi.hProcess,1); 
        return 1;
    }

    HANDLE hRemoteThread = CreateRemoteThread(pi.hProcess, NULL, 0, (LPTHREAD_START_ROUTINE)remoteInit, remoteArgsMem, 0, NULL);
    if (!hRemoteThread) { 
        print_err("CreateRemoteThread(Init)"); 
        VirtualFreeEx(pi.hProcess, remoteArgsMem, 0, MEM_RELEASE); 
        CloseHandle(remoteDup); FreeLibrary(local); 
        CloseHandle(hMap); 
        TerminateProcess(pi.hProcess,1); 
        return 1; 
    }

    WaitForSingleObject(hRemoteThread, INFINITE);
    DWORD exitCode = 0;
    GetExitCodeThread(hRemoteThread, &exitCode);
    CloseHandle(hRemoteThread);
    VirtualFreeEx(pi.hProcess, remoteArgsMem, 0, MEM_RELEASE);
    CloseHandle(remoteDup);
    FreeLibrary(local);

    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(hMap);
    std::cout << "Server exited.\n";
    return 0;
}