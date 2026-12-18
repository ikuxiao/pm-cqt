# pmc 安装和项目配置

运行 Windows x64 安装包并打开 pmc。安装目录包含程序、JSON Schema、示例配置和 AI 指引。上方的「配置目录」打开当前数据目录下的 `config`。默认布局如下。

```text
%LOCALAPPDATA%\LocalPulse\
└─ config\
   ├─ shared\config.json
   └─ projects\
      ├─ example-web\config.json
      └─ another-project\config.json
```

把 `examples/config` 中需要的目录复制到这个位置，或按 `project-config.schema.json` 生成 JSON。每个项目使用一个 `config.json`。文件保存为 UTF-8。目录名使用 1–64 位小写英文字母、数字、短横线或下划线，首位使用字母或数字。显示名由文件里的 `project` 决定。项目名和服务 ID 都必须全局唯一。`state.json` 由程序管理，用来保存选项卡顺序和草稿箱，创建新项目时直接放入项目文件即可。

| 字段 | 用途 |
| --- | --- |
| `version` | 配置格式版本，填写整数 `1` |
| `project` | 显示名。公共服务文件固定为 `公共服务` |
| `services` | 服务数组，可以为空 |
| `mysqlMode` | 可选。默认 `local`，也可设为 `docker` |
| `nginx` | 可选。仅公共服务文件支持，填本机 `executable` 和主配置文件 `config` |

服务必填字段是 `id`、`name`、`type`、`layer`、`port`。类型支持 `Java`、`Node`、`Python`、`Docker`、`Native`。分层为 `0` 基础中间件、`1` 后端、`2` 前端。端口填写本机 TCP 端口，`0` 表示无需等待监听。

- **本机托管**。设置已存在的 `directory` 和 `start`。命令对象填 `program`、`arguments` 和可选的 `environment`。程序写 PATH 中的 `.exe` 文件名或本机绝对路径。参数数组按实际参数逐项填写，例如 `["-jar", "target/service.jar", "--server.port=8080"]`。需要脚本时显式填写解释器。可选的 `stop` 和 `build` 采用相同结构。Docker 需配置对应的停止命令，启动命令应保持前台运行。
- **外部监控**。使用 `"observe": true` 和实际端口。Windows SCM 服务用 `windowsService` 写实际服务名，类型选 `Native`，分层选 `0`。
- **公共依赖**。把共用服务集中放在 `shared/config.json`。项目服务用 `requiresPort` 引用一个前置本机 TCP 端口。项目一键启动会先处理该端口匹配的公共服务。单独启动应用服务前先确认前置端口就绪。
- **MySQL 切换**。本机提供方使用 `mysqlRole: "local"`，可放在「公共服务」。项目自己的 Docker 提供方使用 `mysqlRole: "docker"`，使用独立监听端口。支持该切换的 Java 客户端使用 `mysqlRole: "client"`，并从 pmc 传入的 `--OKR_MYSQL_HOST` 与 `--OKR_MYSQL_PORT` 取值。普通数据库应用继续使用其本机配置。

### 本机 Docker 监控

从左侧导航或总览打开「本机 Docker」，查看本机容器的镜像、状态与健康信息、资源和端口。自动刷新每 5 秒运行，也可以手动刷新或取消当次采样。只读监控使用固定的本机 Windows 命名管道，兼容已有 v1 配置。

服务行可通过 `start` 的结构化命令关联容器。单容器使用 `docker.exe run --name cache-local …` 或 `docker.exe container start cache-local`。Compose 可使用 `docker.exe compose --project-name demo up cache`，该行采集 Compose 服务 `cache` 的常规容器副本。总览根据完整容器 ID 和 Windows 进程 PID 去重。未绑定的容器、已停止的容器和 Compose 的 one-off 容器仍可在「本机 Docker」列表查看。
- **绑定其他文件**。`configFile` 可绑定应用自己的配置文件，`logFile` 可跟踪日志，`repository` 可绑定 Git 工作区。三项使用本机绝对路径。将配置交给其他电脑时，相应应用文件仍由项目维护，并把路径改为目标电脑上的实际位置。

## 编辑服务命令

本机托管服务的「更多 → 编辑命令」可设置一个共用工作目录和构建、启动、停止、重启命令。程序和目录可点击浏览。每个参数单独占一行，含空格或引号的参数原样传给程序。新增环境变量时填写名称和值，值以密码框显示。「预览」显示当前页将使用的程序、工作目录和参数，隐藏环境变量值及识别出的敏感参数。「恢复默认」撤销对本次打开时草稿的修改。取消关闭表单。

保存会先验证命令，在数据目录的 `backups/config` 写入原配置备份，再原子替换对应项目配置。命令会在下次手动或批量操作时生效。对运行中服务变更工作目录、启动、停止或重启命令会被拦截。可以保存与当前服务进程绑定无关的构建命令。观察服务和 SCM 服务沿用各自控制方式，Docker 继续使用本机引擎及停止后启动。

可选的 `restart` 使用与 `start` 相同的结构。省略时沿用先停后启。明确配置后，服务行的普通重启会在原托管进程已就绪时执行该命令。命令必须退出 0，原进程必须存活，配置了端口时原进程须继续或重新监听该端口。适用于应用在进程内部重启组件的本机入口。需要更换服务进程时使用默认的先停后启。独立重启仅可在本机发起，Maven 快速重启及构建启动仍由 Maven 菜单处理。

从 pmc 0.3.7 起，使用默认重启流程的本机托管进程可配置 `"readinessPath": "/actuator/health/readiness"`，前提是本机应用已提供这个无认证的就绪端点。设置后普通启动、重启和批量启动等待本机 IPv4 回环端口由该托管进程监听且 HTTP GET 返回 200。探测不使用代理、不跟随重定向。先用隔离数据目录执行 `pmc.exe --data-dir <目录> --check-config` 核对，再尝试启用真实应用端点。早期版本和其他客户端使用的配置副本可省略此字段。

项目与备份 JSON 会保存实际值，分享前请清理凭据。命令预览和日志隐藏已识别的敏感值。为避免敏感启动参数或敏感命名的环境变量写入 pmc 的落地标准输出，pmc 会关闭相应进程的标准输出与错误采集。应用自己的日志文件由应用管理。

## Java Maven 构建

先在顶部菜单备份配置。编辑 Java 服务，从「Maven 选项」填写 reactor 根目录、工具、本机仓库或 settings.xml。工具留空时自动选择项目 Wrapper，其次沿用现有 Maven 工具。选择 mvnd 且找不到工具时会提示后备工具。原构建由 PowerShell 或其他脚本封装时，先核对脚本中的 JDK、Profile、模块参数、仓库参数及其他必要准备步骤。保留原方式即可继续使用脚本。确认能直接调用 Maven 后，可把原参数逐行填进构建参数。启用后可在服务的「更多 → Maven」中执行增量 package 或完整 clean package。

启动已有 JAR 需要本机 java.exe 或 javaw.exe、带 `-jar` 的启动参数、精确的本机 JAR 路径及用于就绪检查的 TCP 端口。给应用保留原 JVM 参数及应用参数。快速重启使用所选 JAR，未编译的源码改动不会生效。构建启动验证新产物后再停止当前托管进程。选择「聚焦日志」可查看失败原因及之前已启动的 JAR 快照路径。需手动回退时，停止当前托管进程，将「Maven 选项」中的 JAR 路径选为该快照，再启动已有 JAR。关闭「启用项目 Maven 构建」可切回原方式。

同根构建使用 `%LOCALAPPDATA%/PM/maven-locks/v1` 下的系统文件锁，两个管理端必须同时支持这一协议。使用目录联接或子模块时，建议确认 reactor 根目录。Profile 决定模块关系或路径包含 Maven 属性时，应填写显式根目录。现有未实现协议的外部构建工具需要自行错开运行。

PMC 为直接调用的 mvnd 构建分配独立的临时 daemon 注册目录。每次构建结束或取消后，PMC 等待该次构建的进程退出，再释放 reactor 锁。该模式每次启动新的 daemon。将工具选回 mvn 可恢复普通 Maven 构建。

安装目录下的 `.agents/skills/pm-config` 含跨端 Schema、模板与合成 Maven 示例。

## 校验与加载

Windows PowerShell 可用以下方式拿到退出码和 JSON。按实际安装路径调整 `$app`。使用自定义数据目录时，同时在校验和打开应用时指定 `--data-dir`，参数值是包含 `config` 的上一级目录。

```powershell
$app = Join-Path $env:LOCALAPPDATA 'Programs/pmc/pmc.exe'
$report = Join-Path ([IO.Path]::GetTempPath()) ('localpulse-config-' + [guid]::NewGuid() + '.json')
$check = Start-Process -FilePath $app -ArgumentList '--check-config' `
    -RedirectStandardOutput $report -WindowStyle Hidden -Wait -PassThru
Get-Content -LiteralPath $report -Raw -Encoding UTF8
$check.ExitCode
```

退出码 `0` 表示配置通过校验，`1` 表示 `issues` 中有问题。校验检查配置结构、项目和服务 ID、本机工作目录、命令程序、绑定配置文件的可读性及 Nginx 配置和 include。应用自己的配置语义、端口连通及启动结果仍由本机实测。校验不会执行启动、构建或停止命令。

生成或编辑文件后，点击「配置目录」旁的「重新加载配置」。成功后当前项目仍存在时会保留选中状态。构建或启停正在执行时，请等操作完成后再点。运行或监听中的服务可保留 ID 和运行配置并调整显示名或构建命令。删除服务、改 ID 或改动正在使用的启动配置会提示处理冲突。若校验失败，管理器继续使用现有配置，应用内配置保存会暂停。编辑磁盘原文件修复问题后重新加载即可。

运行中重新加载不会迁移或修复磁盘上的项目配置。由旧版升级时，如果还没有独立配置，首次打开会拆分已有的 `projects.json`，并迁移已有的 Nginx 绑定。原文件保留作备份。

使用 AI 时可复制下面的要求。

> 读取本安装目录的 AGENTS.md、CONFIGURATION.md、project-config.schema.json 和 examples。根据我指定的本机项目目录核对真实启动、构建与停止方式。为每个项目生成独立 config.json，把共享依赖合并到公共服务。用 --check-config 返回实际 JSON 和退出码，列出仍需要我提供的信息。生成配置期间只校验文件。

### 导入、备份与恢复

在 pmc 顶部打开「导入 / 备份 / 恢复」。导入支持 v1 单项目 JSON 和 `pm-config-backup` v1 全量备份，按项目合并。选择「恢复备份」时，当前有效目录将按备份整体恢复。应用列出变更范围和脱敏命令摘要，确认写入前会先保存本机自动备份。打开「恢复备份」可找到这些文件。

备份可能包含敏感命令或环境变量，仅在本机妥善保管，避免提交到 Git。跨版备份包含项目和公共服务配置，草稿箱保留在 pmc 本机数据目录。自动生成配置的 `pm-config` Skill 在源代码仓库的 `.agents/skills/pm-config/`。

## Java 增量编译与开发运行

从「更多 → 编辑服务 → Maven 选项」填写 reactor 根目录与开发运行 JSON 的本机绝对路径。开启增量编译后，普通「构建」「启动」「重启」以及项目批量操作会对该服务使用开发运行方式。关闭恢复原配置命令，停止后的下次启动应用新设置。若服务正在以普通方式运行且缺少可回退的产物快照，先停止，再启动开发运行。切换设置不会执行命令。

开发运行适用于以标准 `src` 目录布局编译的 Maven 3.9 reactor，需要本机 JDK 17 或 21、已离线缓存的依赖、可直接在 classpath 上执行的主类、以及本机就绪端口。它用 Maven `compile` 执行到编译的生命周期，生成不可变的运行 classpath。包装脚本特有的资源生成、包后重定位、签名、发布和集成测试等仍由普通打包流程负责。依赖这些步骤启动的项目请保留普通模式。

以下是合成开发配方。用本机实际盘符路径、模块、主类和参数替换示例。其中 `repository` 指本机 Maven 缓存目录，`module` 是 reactor 根目录下的相对模块路径或 `.`，`profiles` 是逗号分隔的名称，`properties` 是 `名称=值` 字符串数组。请用回环配置和现有的真实就绪端点验证启动。生成后的 JSON 保存在本机。

```json
{
  "version": 1,
  "maven": "C:/dev/tools/apache-maven-3.9.0/bin/mvn.cmd",
  "repository": "C:/dev/cache/maven",
  "module": "example-app",
  "profiles": "local",
  "properties": ["feature.enabled=true"],
  "mainClass": "example.LoopbackApplication",
  "jvmArguments": ["-Xmx512m"],
  "arguments": ["--server.address=127.0.0.1", "--server.port=38123"]
}
```

检查开发运行日志中 Maven 编译、复用和就绪的分段耗时。源码、POM、资源和配方变化会重新检查。编译或启动失败时，查看日志并核对上次可用的进程或快照。可随时关闭开发运行开关，使用原 Maven 打包、启动和重启命令。

日志将 pmc 根据依赖图计算的影响范围和 Maven 编译器实际报告的模块、源码数分开显示。首次编译会执行完整的选定 reactor，之后仍由 Maven 决定需要重编的依赖和模块。Maven 日志格式无法识别时，实际编译数会标记为不可用。

遇到 Maven 反复报告同一个 `packge-info.java` 过期时，可以评估在开发运行配方中增加 `"normalizePackageInfo": true`，缺省为 `false`。设置仅适用于源码目录中只包含注释和匹配包声明的误拼文件，且同目录没有正确拼写的文件。pmc 在临时 staging 使用正确的 `package-info.java` 名称，使 Maven 能记录对应输出。先在隔离副本验证编译、注解处理和就绪，再用于该服务。依赖原文件名、或需要保持类文件集合完全一致的项目应保留默认。切回 `false` 会重新准备 staging，普通打包和原项目目录始终使用原文件名。

## Maven 构建线程数

从服务行「构建」或顶部「构建项目」选择 1–8 线程。未配置时初选 4。每个服务和项目分别记录上次确认的选项。项目选择用于该项目中的可设线程 Maven 服务。取消不会执行构建，也不会保存选择。选择「沿用各服务配置」保留显式线程设置，对未配置的服务使用 4 线程。线程选择独立于增量编译开关。

兼容的 PowerShell 离线脚本使用 `-File` 指向本机脚本，`-Maven` 指向本机 `mvn.cmd`，并用 `& $Maven @arguments` 调用 Maven，参数数组显式以 `-o` 或 `--offline` 开头。pmc 可在原配置上自动使用随附的线程转发脚本，无需手改工具路径。构建日志中的 `PMC Maven reactor threads: 4` 等记录显示实际转发值。其他构建参数以及包装脚本的打包和校验继续生效。

已经手动配置 `Invoke-OfflineMaven.ps1` 的服务仍可使用。保留原有的 `PMC_LOCAL_MAVEN` 绝对路径和显式 `PMC_LOCAL_MAVEN_THREADS` 值。命令之外的线程偏好保存在本机数据目录。

对于在独立一行直接调用本机 Maven 3.9 `mvn.cmd` 的离线 PowerShell 脚本，pmc 也可按次通过 `MAVEN_ARGS` 设置线程数。该入口要求命令行显式包含 `-o` 或 `--offline`、没有竞争的线程参数，并用 Maven 自身的并发日志核对实际值。

## 安装到本地 Maven 仓库

在「更多 → 编辑服务 → Maven 选项」按服务保存「安装到本地 Maven 仓库」。默认关闭，沿用原 `package` 或增量编译流程。开启后，「构建」和「构建项目」对该服务执行一次 `install` 生命周期，保留离线、线程与 reactor 参数。启动和重启保持各自的配置。日志显示 Maven 目标和传入线程。

适用于受管 Maven 和兼容的离线 PowerShell 包装脚本。对直接调用的脚本，pmc 校验脚本摘要并在内存中将该调用末尾的单个 `package` 改为 `install`。要求脚本不依赖自身路径和位置参数。其他脚本可在确认目标后迁移到参数化包装或保持自定义构建命令。测试请使用单独的本地仓库，检查生成的 JAR 和 POM，然后从独立项目离线解析该依赖。

日志支持 UTF-8 和常见 Windows GBK 输出，实时日志与历史搜索使用同一解码规则。命令本身应以一致的编码输出每行。若上游进程已经输出了替换字符，需修复该进程的输出设置。

前端、Python 和容器构建继续使用各自已配置的命令。
