#pragma once

#include "storage.h"

namespace lp {

enum class MavenBuild { Default, Incremental, Full };
struct MavenInvocation {
    Command command;
    QString root;
    QString notice;
    QString nativeArguments;
    QString daemonLauncher;
    bool native = false;
};

bool prepareMavenInvocation(const Service &service, MavenBuild mode, MavenInvocation &invocation, QString &error);
bool isolateMavenDaemon(MavenInvocation &invocation, const QString &directory, QString &error);
QString mavenReactor(const Service &service, QString &error);
bool executableJar(const QString &path, QString &error);
QString mavenJarPath(const Service &service);
QString mavenJarModule(const Service &service);
bool jarLaunchCommand(const Service &service, const QString &stagedJar, Command &command, QString &error);
bool prepareMavenDevelopment(const Service &service, const QString &result, MavenInvocation &invocation, QString &error);

}
