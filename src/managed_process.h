#pragma once

#include <QString>
#include <QByteArray>
#include <functional>
#include <memory>
#include <optional>

class QProcess;

namespace lp {

QString quoteWindowsArgument(const QString &argument);

struct ProcessIdentity {
    quint32 pid = 0;
    quint64 creation = 0;
    QString executable;
};

class ManagedProcess {
public:
    enum class Mode { Persistent, CombinedOutput, SeparateOutput };
    ~ManagedProcess();
    ManagedProcess(const ManagedProcess &) = delete;
    ManagedProcess &operator=(const ManagedProcess &) = delete;
    const ProcessIdentity &identity() const { return process; }
    std::optional<quint32> exitCode() const;
    bool requestClose() const;
    bool terminate() const;
    bool terminateTree() const;
    bool finishJob() const;
    bool preserveChildren() const;
    QByteArray readOutput(bool standardError = false) const;

    static std::shared_ptr<ManagedProcess> attach(const ProcessIdentity &identity);
    static std::shared_ptr<ManagedProcess> start(const QProcess &command, const QString &stdoutPath,
        const QString &stderrPath, const std::function<bool(const ProcessIdentity &)> &record, QString &error,
        Mode mode = Mode::Persistent);

private:
    ManagedProcess(void *handle, ProcessIdentity identity, void *job = nullptr,
                   void *output = nullptr, void *errorOutput = nullptr);
    void *handle;
    void *job;
    void *output;
    void *errorOutput;
    ProcessIdentity process;
};

}
