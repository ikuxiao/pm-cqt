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
- **MySQL 切换**。本机提供方使用 `mysqlRole: "local"`，可放在「公共服务」。项目自己的 Docker 提供方使用 `mysqlRole: "docker"`，使用独立监听端口。支持该切换的 Java 客户端使用 `mysqlRole: "client"`，并从 pmc 传入的 `--MYSQL_HOST` 与 `--MYSQL_PORT` 取值。普通数据库应用继续使用其本机配置。

### 本机 Docker 监控

从左侧导航或总览打开「本机 Docker」，查看本机容器的镜像、状态与健康信息、资源和端口。自动刷新每 5 秒运行，也可以手动刷新或取消当次采样。只读监控使用固定的本机 Windows 命名管道，兼容已有 v1 配置。

服务行可通过 `start` 的结构化命令关联容器。单容器使用 `docker.exe run --name cache-local …` 或 `docker.exe container start cache-local`。Compose 可使用 `docker.exe compose --project-name demo up cache`，该行采集 Compose 服务 `cache` 的常规容器副本。总览根据完整容器 ID 和 Windows 进程 PID 去重。未绑定的容器、已停止的容器和 Compose 的 one-off 容器仍可在「本机 Docker」列表查看。
- **绑定其他文件**。`configFile` 可绑定应用自己的配置文件，`logFile` 可跟踪日志，`repository` 可绑定 Git 工作区。三项使用本机绝对路径。将配置交给其他电脑时，相应应用文件仍由项目维护，并把路径改为目标电脑上的实际位置。

## 编辑服务命令

本机托管服务的「更多 → 编辑命令」可设置一个共用工作目录和构建、启动、停止、重启命令。程序和目录可点击浏览。每个参数单独占一行，含空格或引号的参数原样传给程序。新增环境变量时填写名称和值，值以密码框显示。「预览」显示当前页将使用的程序、工作目录和参数，隐藏环境变量值及识别出的敏感参数。「恢复默认」撤销对本次打开时草稿的修改。取消关闭表单。

保存会先验证命令，在数据目录的 `backups/config` 写入原配置备份，再原子替换对应项目配置。命令会在下次手动或批量操作时生效。对运行中服务变更工作目录、启动、停止或重启命令会被拦截。可以保存与当前服务进程绑定无关的构建命令。观察服务和 SCM 服务沿用各自控制方式，Docker 继续使用本机引擎及停止后启动。

可选的 `restart` 使用与 `start` 相同的结构。省略时沿用先停后启。明确配置后，服务行的普通重启会在原托管进程已就绪时执行该命令。命令必须退出 0，原进程必须存活，配置了端口时原进程须继续或重新监听该端口。适用于应用在进程内部重启组件的本机入口。需要更换服务进程时使用默认的先停后启。独立重启仅可在本机发起，Maven 快速重启及构建启动仍由 Maven 菜单处理。

从 pmc 0.3.7 起，使用默认重启流程的本机托管进程可配置 `"readinessPath": "/actuator/health/readiness"`，前提是本机应用已提供这个无认证的就绪端点。设置后普通启动、重启和批量启动等待本机 IPv4 回环端口由该托管进程监听且 HTTP GET 返回 200。探测不使用代理、不跟随重定向。请使用 1 秒内完成且响应正文最多 4 KiB 的轻量就绪端点。先用隔离数据目录执行 `pmc.exe --data-dir <目录> --check-config` 核对，再尝试启用真实应用端点。早期版本和其他客户端使用的配置副本可省略此字段。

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

## Maven 离线包装脚本

已有离线 PowerShell 构建脚本如果接受 `-Maven` 参数，可在服务行「更多 → 编辑命令 → 构建」中使用安装目录随附的 `Invoke-OfflineMaven.ps1`。先在隔离副本核对当前模块的插件与构建结果。

1. 备份当前配置。在构建参数列表保留 `-Maven`，把它下一行的 Maven 路径替换成安装目录中 `Invoke-OfflineMaven.ps1` 的本机绝对路径。
2. 在同一构建命令的环境变量中填写 `PMC_LOCAL_MAVEN`，值为原来的 `mvn.cmd` 绝对路径。填写 `PMC_LOCAL_MAVEN_THREADS` 作为默认值，支持 `1` 至 `8`，可从 `2` 开始。
3. 保存后使用同一行的「构建」或顶部「构建项目」。对已接入该启动器或已启用原生 Maven 构建的服务，可在本次构建前沿用服务配置或选 1–8 个线程。未接入 Maven 的构建按原配置运行。临时选择不会写回配置。选择两线程时，日志应出现 `PMC Maven reactor threads: 2` 和 Maven 的 reactor 线程数。源代码、配置资源、依赖、打包目标、离线约束与输出校验仍由原构建脚本处理。构建失败时，pmc 保留原失败状态和日志。
4. 将线程数设回 `1` 可恢复原来的 Maven 参数。也可以恢复 `-Maven` 的原绝对路径并删除这两个环境变量。普通启动仍使用该服务原先配置的启动命令及产物路径。

前端、Python 和容器构建继续使用各自已配置的命令。
