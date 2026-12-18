#include "win_probe.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winsvc.h>
#include <iphlpapi.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <algorithm>
#include <memory>
#include <type_traits>
#include <vector>

namespace lp {
namespace {
template<class Table, class Append>
bool readTable(ULONG family, Append append)
{
    DWORD size = 0;
    const auto initial = GetExtendedTcpTable(nullptr, &size, FALSE, family, TCP_TABLE_OWNER_PID_LISTENER, 0);
    if (initial == NO_ERROR && size == 0)
        return true;
    if (initial != ERROR_INSUFFICIENT_BUFFER)
        return false;
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::vector<DWORD> buffer((size + sizeof(DWORD) - 1) / sizeof(DWORD));
        const auto result = GetExtendedTcpTable(buffer.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_LISTENER, 0);
        if (result == NO_ERROR) {
            const auto table = reinterpret_cast<const Table *>(buffer.data());
            for (DWORD i = 0; i < table->dwNumEntries; ++i)
                append(table->table[i]);
            return true;
        }
        if (result != ERROR_INSUFFICIENT_BUFFER)
            break;
    }
    return false;
}

quint64 ticks(const FILETIME &t)
{
    return (quint64(t.dwHighDateTime) << 32) | t.dwLowDateTime;
}

std::optional<bool> isServiceProcess(quint32 pid)
{
    const std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, decltype(&CloseServiceHandle)>
        manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ENUMERATE_SERVICE), CloseServiceHandle);
    if (!manager)
        return {};
    std::vector<DWORD> buffer(256 * 1024 / sizeof(DWORD));
    DWORD resume = 0;
    for (;;) {
        DWORD needed = 0, count = 0;
        const auto complete = EnumServicesStatusExW(manager.get(), SC_ENUM_PROCESS_INFO,
            SERVICE_WIN32, SERVICE_ACTIVE, reinterpret_cast<BYTE *>(buffer.data()),
            DWORD(buffer.size() * sizeof(DWORD)), &needed, &count, &resume, nullptr);
        if (!complete && (GetLastError() != ERROR_MORE_DATA || !count))
            return {};
        const auto services = reinterpret_cast<const ENUM_SERVICE_STATUS_PROCESSW *>(buffer.data());
        for (DWORD i = 0; i < count; ++i) {
            if (services[i].ServiceStatusProcess.dwProcessId == pid)
                return true;
        }
        if (complete)
            return false;
    }
}
}

WindowsServiceStatus windowsServiceStatus(const QString &name)
{
    const auto manager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!manager)
        return {};
    const auto service = OpenServiceW(manager, reinterpret_cast<LPCWSTR>(name.utf16()), SERVICE_QUERY_STATUS);
    DWORD bytes = 0;
    SERVICE_STATUS_PROCESS status{};
    const bool available = service && QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
        reinterpret_cast<BYTE *>(&status), sizeof(status), &bytes);
    if (service)
        CloseServiceHandle(service);
    CloseServiceHandle(manager);
    if (!available)
        return {};
    switch (status.dwCurrentState) {
    case SERVICE_RUNNING: return {WindowsServiceState::Running, status.dwProcessId};
    case SERVICE_START_PENDING:
    case SERVICE_CONTINUE_PENDING: return {WindowsServiceState::Starting, status.dwProcessId};
    case SERVICE_STOP_PENDING: return {WindowsServiceState::Stopping, status.dwProcessId};
    case SERVICE_STOPPED: return {WindowsServiceState::Stopped};
    default: return {WindowsServiceState::Paused, status.dwProcessId};
    }
}

QString windowsPowerShell()
{
    wchar_t directory[MAX_PATH]{};
    const auto length = GetSystemDirectoryW(directory, MAX_PATH);
    if (!length || length >= MAX_PATH)
        return {};
    return QString::fromWCharArray(directory, length) + "/WindowsPowerShell/v1.0/powershell.exe";
}

TcpSnapshot tcpListeners()
{
    TcpSnapshot result;
    const auto v4 = readTable<MIB_TCPTABLE_OWNER_PID>(AF_INET, [&](const auto &row) {
        wchar_t address[64]{};
        InetNtopW(AF_INET, &row.dwLocalAddr, address, 64);
        result.listeners.append({ntohs(static_cast<u_short>(row.dwLocalPort)),
                                 row.dwOwningPid, QString::fromWCharArray(address)});
    });
    const auto v6 = readTable<MIB_TCP6TABLE_OWNER_PID>(AF_INET6, [&](const auto &row) {
        wchar_t address[64]{};
        InetNtopW(AF_INET6, row.ucLocalAddr, address, 64);
        auto text = QString::fromWCharArray(address);
        if (row.dwLocalScopeId)
            text += QStringLiteral("%%1").arg(row.dwLocalScopeId);
        result.listeners.append({ntohs(static_cast<u_short>(row.dwLocalPort)), row.dwOwningPid, text});
    });
    result.complete = v4 && v6;
    return result;
}

QHash<quint32, QString> processNames()
{
    QHash<quint32, QString> result;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return result;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            result.insert(entry.th32ProcessID, QString::fromWCharArray(entry.szExeFile));
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return result;
}

std::optional<ProcessInfo> queryProcess(quint32 pid)
{
    const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return {};
    ProcessInfo info;
    FILETIME creation{}, exit{}, kernel{}, user{};
    const bool haveTimes = GetProcessTimes(process, &creation, &exit, &kernel, &user);
    if (haveTimes) {
        info.creation = ticks(creation);
        info.cpuTicks = ticks(kernel) + ticks(user);
    }
    PROCESS_MEMORY_COUNTERS memory{};
    if (GetProcessMemoryInfo(process, &memory, sizeof(memory)))
        info.memory = memory.WorkingSetSize;
    wchar_t path[32768];
    DWORD length = 32768;
    if (QueryFullProcessImageNameW(process, 0, path, &length)) {
        info.executable = QString::fromWCharArray(path, length);
        info.name = info.executable.section(u'\\', -1);
    }
    CloseHandle(process);
    if (!haveTimes && !info.memory && info.name.isEmpty())
        return {};
    return info;
}

QString endListeningProcess(int port, const ExternalProcess &target)
{
    if (port <= 0 || !target.pid || target.pid == GetCurrentProcessId() || !target.creation)
        return QStringLiteral("此进程不能结束。");
    const std::unique_ptr<void, decltype(&CloseHandle)> process(
        OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, target.pid), CloseHandle);
    if (!process) {
        const auto error = GetLastError();
        return QStringLiteral("无法打开 PID %1，进程可能已退出或当前权限不足（Windows 错误 %2）。")
            .arg(target.pid).arg(error);
    }

    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(process.get(), &creation, &exit, &kernel, &user) || ticks(creation) != target.creation)
        return QStringLiteral("PID %1 的进程身份已变更或无法核对，请刷新后重试。").arg(target.pid);
    BOOL critical = FALSE;
    const auto service = isServiceProcess(target.pid);
    if (!service.has_value() || *service || !IsProcessCritical(process.get(), &critical) || critical)
        return QStringLiteral("PID %1 是 Windows 服务或系统进程，或无法确认其类型。").arg(target.pid);

    const auto snapshot = tcpListeners();
    const auto belongsToTarget = [&](const Listener &entry) { return entry.port == port && entry.pid == target.pid; };
    if (!snapshot.complete || std::none_of(snapshot.listeners.cbegin(), snapshot.listeners.cend(), belongsToTarget) ||
        std::any_of(snapshot.listeners.cbegin(), snapshot.listeners.cend(), [&](const Listener &entry) {
            return entry.port == port && entry.pid != target.pid;
        }) || WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT) {
        return QStringLiteral("端口 %1 的监听进程已变更或无法核对，请刷新后重试。").arg(port);
    }
    if (!TerminateProcess(process.get(), 1)) {
        const auto error = GetLastError();
        return QStringLiteral("结束 PID %1 失败（Windows 错误 %2）。").arg(target.pid).arg(error);
    }
    if (WaitForSingleObject(process.get(), 1500) != WAIT_OBJECT_0)
        return QStringLiteral("已请求结束 PID %1，Windows 尚未确认退出。").arg(target.pid);
    return {};
}

unsigned processorCount()
{
    const auto count = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return count ? count : 1;
}

}
