#include <windows.h>
#include "Common.h"
#include "Config.h"
#include "EventPump.h"
#include "Ipc.h"

static SERVICE_STATE g_Service;
static HANDLE g_ConsoleStopEvent;

static BOOL WINAPI ConsoleCtrlHandler(DWORD CtrlType)
{
    if (CtrlType == CTRL_C_EVENT && g_ConsoleStopEvent != NULL)
    {
        SetEvent(g_ConsoleStopEvent);
        return TRUE;
    }
    return FALSE;
}

static void ReportStatus(DWORD State, DWORD Win32ExitCode, DWORD Checkpoint, DWORD WaitHint)
{
    g_Service.Status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_Service.Status.dwCurrentState = State;
    g_Service.Status.dwWin32ExitCode = Win32ExitCode;
    g_Service.Status.dwCheckPoint = Checkpoint;
    g_Service.Status.dwWaitHint = WaitHint;
    g_Service.Status.dwControlsAccepted =
        (State == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    if (g_Service.StatusHandle != NULL)
        SetServiceStatus(g_Service.StatusHandle, &g_Service.Status);
}

static DWORD WINAPI PumpThread(LPVOID Context)
{
    SERVICE_CONFIG *Config = (SERVICE_CONFIG *)Context;
    EventPumpStart(g_Service.StopEvent, Config);
    return 0;
}

static DWORD WINAPI HandlerEx(DWORD Control, DWORD EventType, LPVOID EventData, LPVOID Context)
{
    UNREFERENCED_PARAMETER(EventType);
    UNREFERENCED_PARAMETER(EventData);
    UNREFERENCED_PARAMETER(Context);
    if (Control == SERVICE_CONTROL_STOP || Control == SERVICE_CONTROL_SHUTDOWN)
    {
        ReportStatus(SERVICE_STOP_PENDING, NO_ERROR, 1, 10000);
        SetEvent(g_Service.StopEvent);
    }
    return NO_ERROR;
}

// ServiceMain: Config must outlive ServiceMain if the stop wait times out.
static SERVICE_CONFIG g_Config;
static HANDLE g_PumpThread;

static void WINAPI ServiceMain(DWORD Argc, LPWSTR *Argv)
{
    UNREFERENCED_PARAMETER(Argc);
    UNREFERENCED_PARAMETER(Argv);
    ZeroMemory(&g_Service, sizeof(g_Service));
    g_Service.StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_Service.StatusHandle = RegisterServiceCtrlHandlerExW(
        USB_BFF_SERVICE_NAME, HandlerEx, NULL);
    if (g_Service.StatusHandle == NULL)
    {
        CloseHandle(g_Service.StopEvent);
        g_Service.StopEvent = NULL;
        return;
    }
    ReportStatus(SERVICE_START_PENDING, NO_ERROR, 1, 10000);
    if (ConfigLoad(&g_Config) != ERROR_SUCCESS)
        SvcLog(L"Configuration load failed; using defaults.");
    ReportStatus(SERVICE_RUNNING, NO_ERROR, 0, 0);
    if (IpcStart(g_Service.StopEvent) != ERROR_SUCCESS)
    {
        SvcLog(L"Named pipe IPC could not start.");
    }
    g_PumpThread = CreateThread(NULL, 0, PumpThread, &g_Config, 0, NULL);
    if (g_PumpThread == NULL)
    {
        DWORD Error = GetLastError();
        SvcLog(L"Cannot start the event pump (error %lu).", Error);
        CloseHandle(g_Service.StopEvent);
        ReportStatus(SERVICE_STOPPED, Error, 0, 0);
        return;
    }

    // Run until a stop request arrives, or until the pump ends by itself (unexpected).
    HANDLE Waits[2];
    BOOL PumpExited = FALSE;
    BOOL TimedOut = FALSE;

    Waits[0] = g_Service.StopEvent;
    Waits[1] = g_PumpThread;
    if (WaitForMultipleObjects(2, Waits, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
    {
        SvcLog(L"Event pump exited unexpectedly; stopping the service.");
        PumpExited = TRUE;
    }

    // The bounded wait applies only after the stop request (M3-Design 6.6).
    SetEvent(g_Service.StopEvent);
    IpcStop();
    if (!PumpExited && WaitForSingleObject(g_PumpThread, 10000) == WAIT_TIMEOUT)
    {
        SvcLog(L"Event pump did not stop within 10 seconds.");
        TimedOut = TRUE;
    }
    CloseHandle(g_PumpThread);

    // A pump that did not stop may still wait on the event, so it is left open in that case.
    if (!TimedOut)
    {
        CloseHandle(g_Service.StopEvent);
    }
    ReportStatus(SERVICE_STOPPED, NO_ERROR, 0, 0);
}

static DWORD InstallService(void)
{
    WCHAR Path[MAX_PATH];
    SC_HANDLE SCM, Service;
    DWORD Length = GetModuleFileNameW(NULL, Path, ARRAYSIZE(Path));
    if (Length == 0) return GetLastError();
    SCM = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (SCM == NULL) return GetLastError();
    // quote the binary path (an unquoted path with spaces is a security issue).
    WCHAR Quoted[MAX_PATH + 2];
    swprintf_s(Quoted, ARRAYSIZE(Quoted), L"\"%ls\"", Path);
    // pass Quoted instead of Path to CreateServiceW
    Service = CreateServiceW(SCM, USB_BFF_SERVICE_NAME,
                             USB_BFF_SERVICE_NAME,
                             SERVICE_ALL_ACCESS,
                             SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START,
                             SERVICE_ERROR_NORMAL,
                             Quoted, NULL, NULL, NULL, NULL, NULL);
    if (Service == NULL)
    {
        DWORD Error = GetLastError();
        if (Error == ERROR_SERVICE_EXISTS) Error = ERROR_SUCCESS;
        CloseServiceHandle(SCM);
        return Error;
    }
    CloseServiceHandle(Service);
    CloseServiceHandle(SCM);
    return ERROR_SUCCESS;
}

static DWORD UninstallService(void)
{
    SC_HANDLE SCM = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    SC_HANDLE Service;
    if (SCM == NULL) return GetLastError();
    Service = OpenServiceW(SCM, USB_BFF_SERVICE_NAME, DELETE);
    if (Service == NULL)
    {
        DWORD Error = GetLastError();
        CloseServiceHandle(SCM);
        return Error == ERROR_SERVICE_DOES_NOT_EXIST ? ERROR_SUCCESS : Error;
    }
    // GetLastError() is stale when DeleteService succeeds.
    DWORD Error = DeleteService(Service) ? ERROR_SUCCESS : GetLastError();
    CloseServiceHandle(Service);
    CloseServiceHandle(SCM);
    return Error;
}

int wmain(int Argc, WCHAR **Argv)
{
    if (Argc == 2 && _wcsicmp(Argv[1], L"install") == 0)
        return InstallService() == ERROR_SUCCESS ? 0 : 1;
    if (Argc == 2 && _wcsicmp(Argv[1], L"uninstall") == 0)
        return UninstallService() == ERROR_SUCCESS ? 0 : 1;
    if (Argc == 2 && _wcsicmp(Argv[1], L"console") == 0)
    {
        SERVICE_CONFIG Config;
        HANDLE StopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (StopEvent == NULL)
        {
            fwprintf(stderr, L"Cannot create stop event (error %lu).\n", GetLastError());
            return 1;
        }
        g_ConsoleStopEvent = StopEvent;
        if (!SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE))
        {
            DWORD Error = GetLastError();
            g_ConsoleStopEvent = NULL;
            CloseHandle(StopEvent);
            fwprintf(stderr, L"Cannot register console control handler (error %lu).\n", Error);
            return 1;
        }
        if (ConfigLoad(&Config) != ERROR_SUCCESS)
        {
            SvcLog(L"Configuration load failed; using defaults.");
        }
        if (IpcStart(StopEvent) != ERROR_SUCCESS)
        {
            SvcLog(L"Named pipe IPC could not start.");
        }
        EventPumpStart(StopEvent, &Config);
        IpcStop();
        SetConsoleCtrlHandler(ConsoleCtrlHandler, FALSE);
        g_ConsoleStopEvent = NULL;
        CloseHandle(StopEvent);
        return 0;
    }
    SERVICE_TABLE_ENTRYW Table[] = {
        { (LPWSTR)USB_BFF_SERVICE_NAME, ServiceMain },
        { NULL, NULL }
    };
    return StartServiceCtrlDispatcherW(Table) ? 0 : 1;
}
