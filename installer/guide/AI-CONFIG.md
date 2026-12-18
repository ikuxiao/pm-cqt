# 用 AI 为 pmc 生成项目配置

先安装 pmc，在 AI 编程工具中打开要管理的项目根目录。把本文件和 [project-config.schema.json](project-config.schema.json) 一起交给 AI，或让支持 Skill 的工具读取完整的 [pm-config 目录](https://github.com/ikuxiao/pm-cqt/tree/main/.agents/skills/pm-config)。生成后在 pmc 选择「导入 / 备份 / 恢复 → 导入配置」，预览并确认。

## 可复制的提示词

> 请按我提供的 pm-config Skill 或 AI-CONFIG.md，为当前项目生成 pmc 可导入的 v1 配置。只读分析 README、构建文件和本机启动脚本，识别各服务的工作目录、端口、依赖、构建和启动命令。不确定的字段先问我。不要运行项目、联网、读取密钥或修改现有配置。请按 Schema 校验，把结果保存到项目外的下载目录，文件名为 pmc-project.json。若文件已存在，请另存新文件。最后告诉我文件路径和需要确认的项目。

## 文件格式

UTF-8，顶层固定为 `version`、`project` 和 `services`。同名项目再次导入会进入合并或替换预览。保留已登记服务的 ID，每个 ID 在所有有效项目中唯一。示例登记一个观察端口。导入即可查格式，端口没有监听时显示未运行。

```json
{
  "version": 1,
  "project": "Example Local Monitor",
  "services": [
    {
      "id": "example-local-monitor",
      "name": "Example listener",
      "type": "Native",
      "layer": 1,
      "port": 38123,
      "observe": true
    }
  ]
}
```

- `type` 支持 `Java`、`Node`、`Python`、`Docker`、`Native`。 `layer` 为 0 中间件、1 后端、2 前端。同层保持数组顺序。
- `port` 写实际本机 TCP 端口，0 表示没有监听条件。需要指定前置端口时填非零 `requiresPort`。独立公共依赖使用项目名 `公共服务` 的单独文件。
- 托管服务填写已存在的绝对路径 `directory` 和 `start`。`start`、`build`、`stop`、`restart` 都使用 `{"program":"工具.exe","arguments":["单独的参数","下一个参数"],"environment":{}}`。启动用保持前台运行的本机命令。脚本写本机解释器程序和独立参数。Docker 配置对应停止命令。
- 裸端口观察用 `observe: true`，省略托管命令。已登记 Windows 服务可填真实 `windowsService` 名称，并使用 `Native`、层 0 和非零端口。
- `readinessPath` 可为符合配置 Schema 的站内路径。pmc 0.3.8 面向拥有自己 IPv4 回环监听的原生托管进程检查 HTTP 200。需现有无认证端点，且使用默认先停后启。旧版或需要跨客户端导入时省略这个字段。
- `build` 可以保留你审阅过的包装脚本。已配置本地 Maven 构建的服务可用 `maven` 对象，参照 Skill 的字段文档和 Schema。如需检查 Git 工作区、编辑指定配置或跟踪本机日志，可分别填写 `repository`、`configFile`、`logFile`。

如需开发运行，先填写正常打包与启动命令。在确认 JDK、reactor、模块、profile、运行参数、实际就绪端点和可用的本机依赖后，按 [开发运行配置](CONFIGURATION.md#java-增量编译与开发运行) 单独生成配方。服务配置用 `maven.developmentRecipe` 引用本机绝对路径，`maven.developmentEnabled` 默认关闭，确认后可在界面逐服务开启。普通构建的线程偏好由 pmc 独立记录。

开发配方的 `normalizePackageInfo` 默认为 `false`。仅在 Maven 日志证明误拼的包说明源文件会导致重编，且隔离验证通过后，由用户决定是否开启。生成一般配置时省略此项。

`maven.installLocally` 默认关闭。仅在用户要求向指定本地仓库安装制品，并已核对普通构建使用受管 Maven 或[兼容离线脚本](CONFIGURATION.md#maven-构建线程数)时设为 `true`。启用后显式构建执行 `install`，启动和重启仍按开发运行或原启动设置。验收时给 Maven 指定隔离仓库，检查 JAR、POM 和独立依赖解析。

仅在证据明确时生成字段。剔除凭据、令牌、请求头、用户名、私有地址和个人路径。用于本机导入的最终文件需要实际盘符路径，请只保存在本机，勿提交或分享。无法用无凭据的本机开发入口安全启动的服务，先留待确认。

## 校验、导入与撤回

1. 请 AI 用 JSON 解析器及随附 Schema 核对文件。建议用已安装的 pmc 检查独立临时数据目录中的配置副本。副本放在该目录的 `config/projects/example/config.json`，或公共服务的 `config/shared/config.json`。在安装目录用 PowerShell 运行，把路径中的 `example-check` 换成刚创建的临时目录名。
   ```powershell
   $checkDir = Join-Path $env:TEMP 'example-check'
   $check = Start-Process -FilePath '.\pmc.exe' -ArgumentList @(
       '--isolated', '--data-dir', ('"' + $checkDir + '"'), '--check-config'
   ) -Wait -PassThru
   $check.ExitCode
   ```
2. 退出码为 0 后，在 pmc 顶部打开「导入 / 备份 / 恢复」，选择「导入配置」，选仓库外 JSON。检查项目与服务增删、命令摘要及冲突。确认导入前可取消。保留生成文件和变更前备份。
3. 先检查工作目录、脚本、配置来源、本机依赖及端口归属。在新导入的服务行使用普通「构建」和「启动」，核对日志、监听进程及本机业务就绪端点。未配置 HTTP 就绪时，监听成功只表示端口已绑定。
4. 回退时，先通过服务行停止由此配置启动的实例。打开「恢复备份」，选择导入前自动生成的备份，预览整体变更后确认。备份保留在本机数据目录的 `backups/config`。
