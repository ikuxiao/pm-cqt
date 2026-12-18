# 配置与备份字段

## v1 单项目文件

UTF-8 JSON 对象必填 `version: 1`、`project`、`services`。公共服务使用保留名称 `公共服务`，独立于普通项目。服务列表允许为空。

| 字段 | 规则 |
| --- | --- |
| `id`、`name` | 必填非空。ID 在整个有效配置中唯一，已托管服务应保留 ID。 |
| `type` | `Java`、`Node`、`Python`、`Docker` 或 `Native`。 |
| `layer` | `0` 中间件、`1` 后端、`2` 前端。同层顺序沿用数组排序。 |
| `port`、`requiresPort` | 监听端口必填，依赖端口可选，范围均为 0–65535。0 表示未配置，不可依赖自身端口。 |
| `directory` | 构建、启动、停止、重启共用的工作目录。填写现有本机盘符绝对路径，用 `C:/...` 避免反斜杠转义。 |
| `start`、`build`、`stop` | 对象含 `program`、可选的字符串数组 `arguments` 和字符串值对象 `environment`。无需配置的命令可省略或填写 `{"program":"","arguments":[],"environment":{}}`。托管服务需要非空启动程序，Docker 托管还需要停止命令。 |
| `restart` | 可选服务级命令，结构同 `start`，程序非空。存在已审阅的本机重启入口时填写。省略时使用管理器默认的先停止再启动。观察、SCM 和 Docker 服务省略。 |
| `readinessPath` | pmc 0.3.7 可选，同一托管服务拥有的 IPv4 回环端口上的 HTTP 就绪路径。HTTP 200 确认就绪，使用默认重启流程。跨版导入可省略。 |
| `observe` | 设为 `true` 只观察指定的非零端口，不填命令。 |
| `repository`、`configFile`、`logFile` | 可选本机绝对路径。分别指工作区、可编辑配置文件和追加式日志文件。只有明确证据时才写入。 |
| `maven` | 可选 Java 构建对象。`enabled`、`parallelEnabled`、`cleanByDefault`、`fastStartup`、`recordDuration` 使用布尔值。 |
| `project`（服务内） | 可省略。出现时必须和外层名称一致。 |
| `mysqlMode`（项目）和 `mysqlRole`（服务） | 专用于配置好的 MySQL 模式。分别支持 `local/docker` 和 `local/docker/client`，缺少明确证据时省略。 |
| `windowsService` | 可选原生 Windows 服务名，仅用于已登记服务，要求 `Native`、层 0、非零端口。 |
| `nginx`（项目） | 仅 `公共服务` 可配置。选填对象，含本机路径 `executable` 和 `config`。 |

命令应以前台模式启动所配置服务，参数逐项分开。只依赖用户本机的已知工具或开发依赖。Windows PowerShell 脚本需要显式选择解释器，并且应由用户先审阅。不要将共享团队配置指向个人盘符或私密文件。若仅生成跨版配置，请优先省略专用于某一端运行时的字段。

合成示例中 `demo.config.json` 展示 pmg 风格的可选命令省略，`shared.config.json` 展示 pmc 的空命令占位。示例只登记观察端口，可以在没有合成进程的机器上导入检查格式。托管示例需以实际本机工作目录和进程命令替换模板值。

`commands.config.json` 展示带独立重启命令的四个结构化入口。pmc 的独立重启要求原托管进程继续存活，已设置端口时须由同一进程恢复监听。该字段需要客户端支持。迁移到较早版本前，使用编辑器清除独立重启字段，或使用添加该字段之前的备份。

`maven.root` 指 reactor 根目录，`jar` 指需要验证和启动的确切 JAR 文件。根目录以及 `repository`、`settings` 都是本机盘符的绝对路径。JAR 路径也可为工作目录内的斜线分隔相对路径。这里的 Maven `repository` 是依赖本地仓库，服务顶层同名字段是 Git 工作区。工具选择 `executable` 支持 `auto`、`wrapper`、`mvn`、`mvnd` 或已审阅的本机绝对工具路径。自动选择优先项目 Wrapper。`mvnd` 找不到时使用 `fallback`，默认 `mvn`。`threads` 为非负整数，0 沿用命令或默认值。`parallelEnabled` 显式设为 `false` 时使用单线程，普通 Maven 构建未配置时采用 4。默认执行 `package`，可单独选择 `clean package`。需要跳过测试的项目可显式保留或添加 `-DskipTests`。

## v1 跨版备份

顶层 `format` 为 `pm-config-backup`、`version` 为 1。普通项目在 `projects` 数组内使用 `{"slug":"demo","config":{…}}`，顺序为项目顺序。`shared` 单独保存公共服务的 v1 原始对象或 `null`。slug 使用不超过 64 个小写英文字母、数字、下划线和短横线，首字符为字母或数字，避开 Windows 保留设备名，各项不重复。

备份只包含有效项目、公共服务及配置字段。草稿箱留在各自应用的本机数据目录；证书、身份、连接、日志内容、运行历史和环境扫描记录不属于交换格式。普通导入通过同名项目合并，覆盖该项目时用预览确认。全量恢复遵循备份中的项目顺序，备份之外的有效项目会从配置中移除。pmc 将已存在的公共服务标签保持在本机原位置，新公共服务标签放到末尾。

Schema 检查形状；应用还会检查重复 JSON 键、跨项目 ID、项目名和 slug 冲突、路径、运行中绑定和磁盘并发修改。应用内的「恢复备份」默认打开 pmc 本机自动备份目录。配置支持先预览和取消；磁盘提交开始后会完成写入或回滚。

在 pmc 0.3.8 中，可按服务选用 `maven.developmentEnabled` 和 `maven.developmentRecipe`。旧配置默认关闭。配方是独立本机文件，请据实际 reactor、JDK、运行参数及就绪端点生成并在隔离环境核对。普通构建线程的界面偏好独立保存在本机。

`maven.installLocally` 是默认关闭的布尔选项。开启后让支持的显式服务构建及项目构建使用 Maven `install`，不改变启动或重启方式。写入前核对 Maven 本地仓库与兼容入口，并用隔离仓库验证。
