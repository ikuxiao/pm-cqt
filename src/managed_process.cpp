#include "managed_process.h"

#include <QDir>
#include <QProcess>
#include <QScopeGuard>
#include <windows.h>
#include <utility>
#include <vector>

namespace lp {
namespace {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

QString systemError()
{
    return QStringLiteral("Windows 进程操作失败（错误码 %1）。").arg(GetLastError());
}

ProcessIdentity identify(HANDLE handle, quint32 pid)
{
    FILETIME creation{}, exit{}, kernel{}, user{};
    wchar_t image[32768];
    DWORD length = DWORD(std::size(image));
    if (!GetProcessTimes(handle, &creation, &exit, &kernel, &user) ||
        !QueryFullProcessImageNameW(handle, 0, image, &length))
        return {};
    return {pid, (quint64(creation.dwHighDateTime) << 32) | creation.dwLowDateTime,
            QDir::fromNativeSeparators(QString::fromWCharArray(image, length))};
}

}

// Quote the UTF-16 argument according to Windows C runtime command-line parsing.
QString quoteWindowsArgument(const QString &argument)
{
    if (!argument.isEmpty() && !argument.contains(u' ') && !argument.contains(u'\t') && !argument.contains(u'"'))
        return argument;
    QString result(1, u'"');
    qsizetype slashes = 0;
    for (const auto character : argument) {
        if (character == u'\\') {
            ++slashes;
            continue;
        }
        result += QString(character == u'"' ? 2 * slashes + 1 : slashes, u'\\');
        result += character;
        slashes = 0;
    }
    return result + QString(2 * slashes, u'\\') + u'"';
}

namespace {
Handle openStream(const QString &name, DWORD access, DWORD disposition)
{
    const auto path = QDir::toNativeSeparators(name).toStdWString();
    SECURITY_ATTRIBUTES attributes{sizeof(attributes), nullptr, TRUE};
    const auto file = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  &attributes, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
    return Handle(file != INVALID_HANDLE_VALUE ? file : nullptr, CloseHandle);
}

bool openPipe(Handle &reader, Handle &writer)
{
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read = nullptr, write = nullptr;
    if (!CreatePipe(&read, &write, &inherit, 65536))
        return false;
    reader.reset(read);
    writer.reset(write);
    return SetHandleInformation(reader.get(), HANDLE_FLAG_INHERIT, 0);
}

struct CloseRequest {
    DWORD pid;
    bool posted = false;
};

BOOL CALLBACK postClose(HWND window, LPARAM value)
{
    auto &request = *reinterpret_cast<CloseRequest *>(value);
    DWORD owner = 0;
    GetWindowThreadProcessId(window, &owner);
    if (owner == request.pid)
        request.posted |= PostMessageW(window, WM_CLOSE, 0, 0);
    return TRUE;
}
}

ManagedProcess::ManagedProcess(void *value, ProcessIdentity identity, void *jobHandle, void *outputHandle, void *errorHandle)
    : handle(value), job(jobHandle), output(outputHandle), errorOutput(errorHandle), process(std::move(identity)) {}

ManagedProcess::~ManagedProcess()
{
    if (job)
        CloseHandle(job);
    if (output)
        CloseHandle(output);
    if (errorOutput)
        CloseHandle(errorOutput);
    CloseHandle(handle);
}

std::optional<quint32> ManagedProcess::exitCode() const
{
    DWORD code = 1;
    if (WaitForSingleObject(handle, 0) != WAIT_OBJECT_0)
        return {};
    GetExitCodeProcess(handle, &code);
    return quint32(code);
}

bool ManagedProcess::requestClose() const
{
    CloseRequest request{process.pid};
    if (!exitCode())
        EnumWindows(postClose, reinterpret_cast<LPARAM>(&request));
    return request.posted;
}

bool ManagedProcess::terminate() const
{
    if (output)
        return terminateTree();
    return exitCode().has_value() || TerminateProcess(handle, 1) || exitCode().has_value();
}

bool ManagedProcess::terminateTree() const
{
    return job && TerminateJobObject(job, 1);
}

bool ManagedProcess::finishJob() const
{
    if (!job)
        return true;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
    if (!QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &accounting, sizeof(accounting), nullptr))
        return false;
    if (!accounting.ActiveProcesses)
        return true;
    TerminateJobObject(job, 1);
    return false;
}

bool ManagedProcess::preserveChildren() const
{
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    return SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
}

QByteArray ManagedProcess::readOutput(bool standardError) const
{
    const auto pipe = standardError ? errorOutput : output;
    DWORD available = 0;
    if (!pipe || !PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr) || !available)
        return {};
    QByteArray data(qMin(available, DWORD(65536)), Qt::Uninitialized);
    DWORD read = 0;
    if (!ReadFile(pipe, data.data(), DWORD(data.size()), &read, nullptr))
        return {};
    data.resize(read);
    return data;
}

std::shared_ptr<ManagedProcess> ManagedProcess::attach(const ProcessIdentity &identity)
{
    Handle handle(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE,
                              FALSE, identity.pid), CloseHandle);
    if (!handle || WaitForSingleObject(handle.get(), 0) != WAIT_TIMEOUT)
        return {};
    const auto actual = identify(handle.get(), identity.pid);
    if (!actual.creation || actual.creation != identity.creation ||
        actual.executable.compare(identity.executable, Qt::CaseInsensitive) != 0)
        return {};
    return std::shared_ptr<ManagedProcess>(new ManagedProcess(handle.release(), actual));
}

std::shared_ptr<ManagedProcess> ManagedProcess::start(const QProcess &command, const QString &stdoutPath,
    const QString &stderrPath, const std::function<bool(const ProcessIdentity &)> &record, QString &error, Mode mode)
{
    const bool persistent = mode == Mode::Persistent;
    const bool combined = mode == Mode::CombinedOutput;
    Handle readPipe(nullptr, CloseHandle), readError(nullptr, CloseHandle), out(nullptr, CloseHandle), err(nullptr, CloseHandle);
    if (!persistent) {
        if (!openPipe(readPipe, out) || (!combined && !openPipe(readError, err))) {
            error = systemError();
            return {};
        }
    } else {
        out = openStream(stdoutPath.isEmpty() ? QStringLiteral("NUL") : stdoutPath, GENERIC_WRITE,
                         stdoutPath.isEmpty() ? OPEN_EXISTING : CREATE_ALWAYS);
        err = openStream(stderrPath.isEmpty() ? QStringLiteral("NUL") : stderrPath, GENERIC_WRITE,
                         stderrPath.isEmpty() ? OPEN_EXISTING : CREATE_ALWAYS);
    }
    const auto input = openStream("NUL", GENERIC_READ, OPEN_EXISTING);
    if (!out || (!combined && !err) || !input) {
        error = QStringLiteral("无法创建服务日志文件或打开标准输入。");
        return {};
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdOutput = out.get();
    startup.StartupInfo.hStdError = combined ? out.get() : err.get();
    startup.StartupInfo.hStdInput = input.get();
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<quintptr> attributes((bytes + sizeof(quintptr) - 1) / sizeof(quintptr));
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!bytes || !InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) {
        error = systemError();
        return {};
    }
    const auto cleanup = qScopeGuard([&] { DeleteProcThreadAttributeList(startup.lpAttributeList); });
    // Long-lived services must not inherit the management process's handles.
    HANDLE inherited[]{out.get(), input.get(), err.get()};
    if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inherited, sizeof(HANDLE) * (combined ? 2 : 3), nullptr, nullptr)) {
        error = systemError();
        return {};
    }
    auto arguments = quoteWindowsArgument(command.program());
    for (const auto &argument : command.arguments())
        arguments += u' ' + quoteWindowsArgument(argument);
    if (!command.nativeArguments().isEmpty())
        arguments += u' ' + command.nativeArguments();
    auto line = arguments.toStdWString();
    const auto executable = command.program().toStdWString();
    const auto directory = QDir::toNativeSeparators(command.workingDirectory()).toStdWString();
    auto environment = command.processEnvironment().toStringList();
    environment.sort(Qt::CaseInsensitive);
    auto block = environment.join(u'\0').toStdWString();
    block.push_back(L'\0');
    Handle launchJob(CreateJobObjectW(nullptr, nullptr), CloseHandle);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!launchJob || !SetInformationJobObject(launchJob.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        error = systemError();
        return {};
    }
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(executable.c_str(), line.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                        block.data(), directory.c_str(), &startup.StartupInfo, &info)) {
        error = systemError();
        return {};
    }
    Handle process(info.hProcess, CloseHandle), thread(info.hThread, CloseHandle);
    const auto identity = identify(process.get(), info.dwProcessId);
    // Keep incomplete launches in the kill-on-close job until their identity is durable and execution has begun.
    limits.BasicLimitInformation.LimitFlags = 0;
    if (!AssignProcessToJobObject(launchJob.get(), process.get()) || !identity.creation || !record(identity) ||
        ResumeThread(thread.get()) == DWORD(-1) ||
        (persistent && !SetInformationJobObject(launchJob.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))) {
        if (error.isEmpty())
            error = QStringLiteral("无法保存服务进程身份或启动服务。");
        TerminateProcess(process.get(), 1);
        return {};
    }
    return std::shared_ptr<ManagedProcess>(new ManagedProcess(process.release(), identity,
        launchJob.release(), readPipe.release(), readError.release()));
}

}
