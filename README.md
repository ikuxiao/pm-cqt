# pm-cqt · pmc

## 快捷下载 · Windows x64 · v0.3.8

**[下载安装包 EXE](https://github.com/ikuxiao/pm-cqt/releases/download/v0.3.8/pmc-Setup-0.3.8-x64.exe)**　|　**[下载完整压缩包 ZIP](https://github.com/ikuxiao/pm-cqt/releases/download/v0.3.8/pmc-Windows-x64-0.3.8.zip)**　|　**[下载免安装便携版 ZIP](https://github.com/ikuxiao/pm-cqt/releases/download/v0.3.8/pmc-portable-0.3.8-x64.zip)**

首次使用推荐下载**完整压缩包**，解压后运行安装程序。包内附中文使用说明和配置示例。

[最新正式版](https://github.com/ikuxiao/pm-cqt/releases/latest) · **[中文图文手册](installer/guide/USER-GUIDE.md)** · [AI 配置指南](https://github.com/ikuxiao/pm-cqt/releases/download/v0.3.8/AI-CONFIG.md) · [SHA-256 校验清单](https://github.com/ikuxiao/pm-cqt/releases/download/v0.3.8/SHA256SUMS.txt)

## 快速使用：安装后让 AI 配置项目

1. **安装 pmc。** 双击上方的 EXE，或解压完整 ZIP 后运行其中的安装程序。
2. **在 AI 编程工具中打开你要管理的项目根目录。** 选择下面一种方式，把配置规则交给 AI。
   - **支持 Skill**：让 AI 读取整个 [pm-config 文件夹](.agents/skills/pm-config/)，包括 `SKILL.md`、`references` 和 `assets`。
   - **支持文件附件**：把 [AI-CONFIG.md](installer/guide/AI-CONFIG.md) 和 [project-config.schema.json](installer/guide/project-config.schema.json) 一起交给 AI。
3. **复制下面的提示词给 AI。** 生成后记下 JSON 文件的位置。

> 请按我提供的 pm-config Skill 或 AI-CONFIG.md，为当前项目生成 pmc 可导入的 v1 配置。只读分析 README、构建文件和本机启动脚本，识别各服务的工作目录、端口、依赖、构建和启动命令。不确定的字段先问我。不要运行项目、联网、读取密钥或修改现有配置。请按 Schema 校验，把结果保存到项目外的下载目录，文件名为 pmc-project.json。若文件已存在，请另存新文件。最后告诉我文件路径和需要确认的项目。

4. **导入并启动。** 打开 pmc，选择「导入 / 备份 / 恢复 → 导入配置」，选中生成的 JSON。核对目录、端口和命令后确认导入。需要编译的服务先点「构建」，再点「启动」，到「实时日志中心」查看运行结果。

![pmc 0.3.8 合成项目的服务总览，右侧为单服务操作，顶部为项目操作](installer/guide/images/services.png)

在[中文图文手册](installer/guide/USER-GUIDE.md)查看导入预览、构建线程、增量编译开关、日志搜索与检查更新的界面。

pmc 是面向本机开发环境的 Windows x64 桌面应用。界面基于 C++20 和 Qt 6 Widgets，提供分层服务树、实时日志和操作历史。

使用前请阅读[安全与日志说明](SECURITY.md)。本仓库使用通用 MySQL 客户端参数 `--MYSQL_HOST` 和 `--MYSQL_PORT`。远程管理允许回环、RFC 1918 私网地址和 IPv6 本地唯一区域地址。命令校验拒绝共享地址空间 `100.64.0.0/10` 的 IPv4 字面量。

项目采用 [MIT 许可](LICENSE)。安装包包含第三方组件的许可和软件包版本。

## Maven 构建与更新

普通「构建」及「构建项目」会在支持的 Maven 服务上显示线程选择。首次未配置时为 4，可选 1–8，按服务或项目分别记住最后确认的选项。兼容的 PowerShell 离线 Maven 包装脚本可沿用原有配置。

「更多 → 编辑服务 → Maven 选项」提供独立的增量编译和「安装到本地 Maven 仓库」开关，旧配置均默认关闭。开发运行配置、常规打包回退和「检查更新」的使用步骤见 [中文使用说明](installer/guide/USER-GUIDE.md)。

## 构建与部署

使用 MSYS2 UCRT64 工具链，需安装 GCC、CMake、Ninja、Qt 6 Base、OpenSSL、libarchive 和 Git。生成安装包还需要 NSIS。请按本机安装位置调整 `$qtRoot`。以下 PowerShell 命令使用 Qt 6.12.1、GCC 16.2、CMake 和 Ninja 验证，CMake 最低版本为 3.21，Qt 最低版本为 6.4。各步骤应返回退出码 `0`。

```powershell
$qtRoot = 'C:/msys64/ucrt64'
$env:Path = "$qtRoot/bin;$env:Path"
& "$qtRoot/bin/cmake.exe" -S . -B build-release -G Ninja `
  "-DCMAKE_MAKE_PROGRAM=$qtRoot/bin/ninja.exe" `
  "-DCMAKE_CXX_COMPILER=$qtRoot/bin/g++.exe" `
  "-DCMAKE_PREFIX_PATH=$qtRoot" -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
& "$qtRoot/bin/cmake.exe" --build build-release --parallel 2
& "$qtRoot/bin/ctest.exe" --test-dir build-release --output-on-failure
```

应用入口是 `build-release/pmc.exe`。开发时在带 Qt 工具链 PATH 的终端运行。交付给打包流程时使用同一份 Release 程序，安装器由 `installer/` 维护。CMake 也可以生成独立的运行目录供本机部署测试。

发新包时先递增 `CMakeLists.txt` 的 `project(pmc VERSION …)`，重新构建，再执行 `installer/pack.ps1`。该版本同时用于主窗口和关于窗口、Qt 应用元数据、Windows EXE 文件版本与产品版本、安装器界面及卸载项。打包脚本派生安装和便携包名称，并拒绝版本不一致的输入二进制。安装时采用包内版本，同包重装保留同一版本。升级前从托盘退出 pmc，安装后重新打开核对主窗口版本。

```powershell
& "$qtRoot/bin/cmake.exe" --install build-release --prefix build-release/stage
$pulseData = Join-Path ([System.IO.Path]::GetTempPath()) ([guid]::NewGuid().ToString())
New-Item -ItemType Directory -Path $pulseData | Out-Null
$smoke = Start-Process -FilePath '.\build-release\stage\pmc.exe' `
  -ArgumentList @('--isolated', '--smoke-test', '--data-dir', ('"' + $pulseData + '"')) `
  -WindowStyle Hidden -Wait -PassThru
$smoke.ExitCode
```

`--smoke-test` 打开主窗口并在首次事件循环后退出。正常运行可省略此参数，`--data-dir` 可为测试选择临时数据目录。默认数据保存在 `%LOCALAPPDATA%\LocalPulse`，包含项目配置、环境基线与配置快照。数据目录内使用实例锁。配置快照保存文件原文，选用数据目录时应按其内容管理访问权限。

## 使用

主界面顶部的「导入 / 备份 / 恢复」接受 v1 单项目配置和 `pm-config-backup` v1 全量备份。导入按项目合并，恢复按备份替换全部有效项目和公共服务。两种写入都经过预览和确认，并在本机数据目录 `backups/config/` 留存变更前的备份。恢复入口默认打开该目录。草稿箱保留在本机；预览隐藏命令参数和环境变量值。备份可能含敏感命令及环境变量，请仅存本机并避免提交到 Git。

从本机 Git 项目生成可导入配置时，使用 [pm-config Skill](.agents/skills/pm-config/SKILL.md)。目录内含字段说明、JSON Schema、模板和两种命令字段写法的合成示例，可整体复制到其他仓库或显式引用。

安装目录附带 [配置说明](installer/guide/CONFIGURATION.md)、[JSON Schema](installer/guide/project-config.schema.json)、[AI 指引](installer/guide/AGENTS.md) 和 [示例](installer/guide/examples/config)。上方的「配置目录」打开数据目录下的 `config`。普通项目一项目一个 `projects/<slug>/config.json`，共用服务和 Nginx 绑定放在 `shared/config.json`。修改并保存文件后，点击「重新加载配置」。`pmc.exe --check-config` 可先做只读校验。升级时自动拆分旧版目录配置并保留旧文件作备份。

服务行「更多 → 编辑命令」支持本机托管服务的构建、启动、停止和普通重启。可预览工作目录、逐项参数和脱敏环境变量。保存会备份配置，下次操作生效。运行中的启动、停止、重启和工作目录绑定需要先停止服务再修改。可选服务级 `restart` 及兼容旧客户端的回退方式见配置说明。

- 顶部用横向按钮切换项目。项目和服务删除前都需要两次确认，删除的配置可在「草稿箱」恢复。项目恢复包含服务配置和 MySQL 模式。批量启动按基础中间件、后端和前端排序，有配置端口的服务等待监听就绪，批量停止按逆序进行。
- 「构建项目」按基础中间件、后端、前端串行执行当前项目可见服务的构建命令，同层沿用配置顺序。失败后继续执行其余构建，汇总显示成功、失败及未配置数。服务行的「构建」只执行该服务的构建命令。日常运行状态、构建结果和最近成功时间在总览中可分别查看，构建日志可按服务筛选。构建操作本身不会启停服务。
- 托管服务填写本机工作目录，以及启动、构建和可选停止程序。程序输入本机 `.exe` 路径或 PATH 中的程序名，参数框每行对应一个参数，含空格的参数直接填写整行。Java 可用 `java.exe` 启动和 `javac.exe` 编译，Node 可用 `node.exe` 启动脚本。使用 `.cmd`、PowerShell 脚本或其他包装器时需显式配置本机解释器和它的参数。直接启动前台服务进程可得到最准确的 PID 和端口归属。
- 项目共用端口时，「启动来源」显示实际归属及启动方式；归属由 pmc 的托管记录或监听进程可读的工作区路径确定。另一项目和无法识别归属的共用端口显示「端口被占用」，并锁定该行的启停控制。
- 「公共服务」提供本机 Docker Desktop 的状态及启停入口。关闭前会提示容器中断；已登记为公共服务的依赖端口可以在项目一键启动时先行启动。
- 「公共服务」和项目总览逐项显示可识别的本机进程、Windows 服务与容器的 CPU 和内存。顶部按进程 PID 和完整容器 ID 去重汇总有效样本。Windows 进程用工作集，容器用 Docker 报告的内存用量。Linux 容器 CPU% 按本机逻辑 CPU 数折算到总览，缺失、过期和已停止实例的资源栏显示「—」。
- 左侧或总览点击「本机 Docker」可查看本机引擎的容器列表，包括未配置和已停止实例。列表显示镜像、状态和健康信息、端口、Docker CPU% 以及内存用量和可用限额。监控每 5 秒异步刷新，也可手动刷新或取消当次采样。CLI 缺失、引擎不可用、权限不足、空列表、采样失败及过期会分别提示。
- Docker 监控仅使用 `npipe:////./pipe/docker_engine` 和私有临时 CLI 配置。服务行按启动命令绑定 `docker run --name`、`docker start` 的名称或 ID，也支持有明确项目名和单个服务参数的 `docker compose up/start`。Compose 副本按容器分别计入，临时的 one-off 容器仅出现在本机 Docker 列表。监控只读取容器列表和资源样本。
- Docker 使用用户指定的程序和参数，Docker CLI 定向到本机 Windows 命名管道。填写前台启动命令，例如针对该服务的 `docker.exe compose up <service>`，以及显式对应的 `docker.exe compose stop <service>`。需要构建时配置相应的构建命令。服务运行状态以所启动的前台进程和配置端口为依据。
- 「扫描本机监听进程」从 Windows IPv4 和 IPv6 TCP 表读取监听地址、PID 和可见的进程名。配置端口有监听时，托管启动会受阻。外部监听可登记为观察服务，应用显示监听、所属 PID 和可读取的资源数据。CPU 为一秒采样的机器总算力比例，内存为 Windows 进程工作集。
- 日志中心聚合托管进程 stdout/stderr 与已登记的追加日志文件，支持服务、级别、关键词筛选和定位错误。底部抽屉可在聚焦服务与项目全部之间切换。日志缓冲区保留最近 4,000 行，文件尾读以 UTF-8 解码。
- 「日志中心 → 历史搜索与文件」可跨重启搜索全部、指定项目或服务的 UTF-8 日志。结果按页显示，可打开命中来源或选择完整文件，后台会生成脱敏快照。构建与操作日志位于数据目录的 `logs/`，按天和约 16 MiB 分卷。托管服务的完整 stdout/stderr 位于 `service-runtime/`，从 0.3.6 起按启动实例独立保存。可搜索仍在磁盘上的旧版托管日志及已绑定的本机日志。历史搜索读取磁盘，与实时缓冲区独立。
- 左侧「操作记录」显示正在执行的任务、各自已用时间和最近 2,000 条已结束的记录。状态栏显示最近操作及用时。记录位于数据目录的 `operation-history.json`，包含目标、起止时间、结果及毫秒耗时。后台自动轮询不写操作记录。
- 配置页编辑已绑定的 UTF-8 文本文件。预览显示行差异，确认后先留存原始快照再原子替换，写入前会复核外部修改。回滚同样先预览并备份现有内容。支持 UTF-8 BOM、LF 或 CRLF，文件大小上限 1 MiB。
- 环境页扫描 PATH 工具版本、配置的 TCP 端口和工作目录常见依赖清单的 SHA-256。手动保存项目基线，之后重扫可查看差异。Maven 版本取自已安装的核心 JAR 文件名，Docker 版本是 CLI 版本。
- 在服务中绑定本机 Git 工作区。Git 页显示实际分支、工作区是否有改动、本地记录的上游信息和最近提交。切换需选择已存在的本地分支并确认，应用在执行前重新检查工作区是否干净。使用自己的本机开发仓库及其可信配置。
- `Ctrl+K` 打开窗口快捷面板，可筛选命令和服务。全机同时运行一个 pmc 管理器。Windows 系统托盘可用时，关闭窗口会收起到托盘。选择「重启管理端」或「退出管理端」时，从 0.2.4 启动的托管服务继续运行。管理端重新打开后以 PID、进程创建时间和程序路径核对同一实例，并接续读取标准输出和错误日志。使用服务行或项目级停止按钮可显式停止服务。早期版本启动的进程按原版本的退出规则处理。

## Nginx 与局域网

- 顶部切换到「公共服务」，集中查看本机 MySQL、Redis 和 PostgreSQL 的监听端口、PID 与资源占用，逐项启停、重启，或在「配置文件直改」编辑已绑定文件。同一 Redis 实例只登记一次。支持切换本机 MySQL 和项目独立的 Docker MySQL。
- 从「公共服务」总览点击「Nginx 与局域网」可监控 Nginx 主进程并启动、停止、重载或重启。停止会请求正常退出并核对进程状态。
- 从侧栏进入「Nginx 与局域网」，检测运行实例或选择本机 `nginx.exe` 和主配置。规则列表读取配置及其 include，显示监听、路径、目标与原始文件。源配置可在「查看来源」打开。
- 填写物理网卡 IPv4 地址、对外 TCP 端口及本机回环的对内端口。映射写入单独的 `localpulse-lan.conf`，修改前在数据目录中备份。通过 `nginx -t` 后，运行中的实例会重载并核对新 Worker，失败时恢复原配置。
- 「添加入站规则」和「移除入站规则」需要 Windows 管理员权限，作用于所选程序、专用网络网卡、本地地址、端口和本地子网。防火墙配置文件的全局启停由 Windows 管理。

## 验收测试

CTest 使用临时目录、随机回环监听端口、专用进程和隔离 Git 仓库。Git CLI 需要在 PATH 中。核心测试覆盖配置读写、批量顺序、进程生命周期和失败退出、外部端口保护、日志、配置冲突与回滚、环境差异和干净分支切换。界面测试走实际 Widgets 的新增服务、日志筛选、差异写入、基线保存、Git 切换及 Ctrl+K。托盘用例通过原生 Windows 平台测试隐藏与恢复，在系统没有通知区域时跳过。各组明细写入 `build-release/localpulse.*.txt`。

运行时集成测试使用 PATH 中可用的 Node.js 和 JDK。Docker 固定使用已经缓存的本机 Linux 镜像，以独立容器名运行并关闭容器网络。构建使用临时目录中的 `FROM scratch`，且只清理由测试生成的容器和临时镜像。未设置缓存镜像时，Docker 集成案例会跳过。

```powershell
$env:LOCALPULSE_SCREENSHOTS = Join-Path $PWD 'build-release/evidence'
$env:LOCALPULSE_DOCKER_IMAGE = 'alpine:3.22' # 仅在该镜像已缓存时设置
$env:LOCALPULSE_TEST_NGINX = 'C:/Dev/nginx/nginx.exe' # 可选，测试使用该程序的临时副本与专用端口
& "$qtRoot/bin/ctest.exe" --test-dir build-release -V
```

打包与交付验收使用同一份 Release 程序。以下脚本在当前 Windows 桌面会话中执行完整 CTest 回归、隔离安装和卸载，核对便携与安装包内的程序 SHA-256，并用实际 pmg、pmg-agent 双向联调。为 `$pmgExe` 和 `$pmgAgentExe` 填写需要验收的两个 Go 程序的完整路径。

```powershell
$release = 'dist/release'
.\installer\pack.ps1 -Executable build-release/pmc.exe -Toolchain $qtRoot -OutputDirectory $release
.\tests\verify-release.ps1 -Build build-release -Artifacts $release -Toolchain $qtRoot `
  -Pmg $pmgExe -PmgAgent $pmgAgentExe
```

验收脚本使用安装器的 `/S /ISOLATED="<TEMP 下的 pmc-install- 子目录>"` 模式。从空目标开始，后续可更新带隔离安装标记的同一目录。测试注册值写入单独的注册表位置。测试实例以 `--isolated --data-dir <已存在的临时子目录>` 启动，按数据根互斥，远程管理只接受回环 IP。测试使用合成配置和专用服务。截图、测试记录与哈希写入交付目录下的 `screenshots` 和 `evidence`。

`tests/verify-version-upgrade.ps1` 接受上一版安装包，验证升级、同包重装、配置保留与回退。它比较安装包、便携包、已安装 EXE 与运行客户端的版本，并保存主窗口截图。 `pmc.docker-monitor` 使用受控 Docker CLI 替身和回环监听进程，覆盖容器状态、资源去重、异常、取消、轮询、过期提示及远程环境隔离。

## 使用边界

配置编辑使用源码文本视图。Git 提供逐工作区的干净本地分支切换。端口范围是 TCP 监听，Windows 访问权限可能限制可见的 PID 指标。派生进程及容器的停止由已配置的停止命令处理。通过包装脚本、隐式 Compose 项目名或含多个服务的 Compose 命令启动时，可在「本机 Docker」查看容器资源。运行带有远程连接行为的脚本、构建配置和 Git 自定义过滤器超出本机开发用途。

## 远程服务管理

pmc 和 pmg 均可作为远程服务管理的控制端或节点，使用 mTLS、叶证书指纹及按工作区修订和服务动作审批。节点默认关闭监听，通过界面或 `--listen`、`--server` 显式启动。完整配对和操作流程见 [远程服务管理](installer/guide/REMOTE.md)。升级继续读取 `%LOCALAPPDATA%\LocalPulse` 中的历史数据。
