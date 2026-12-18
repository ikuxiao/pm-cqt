# pmc 0.3.7 Windows x64 使用说明

## 快速使用：安装后让 AI 配置项目

1. **安装 pmc。** 双击下载的 EXE，或解压完整 ZIP 后运行其中的安装程序。
2. **在 AI 编程工具中打开你要管理的项目根目录。** 选择下面一种方式，把配置规则交给 AI。
   - **支持 Skill**：让 AI 读取整个 [pm-config 文件夹](https://github.com/ikuxiao/pm-cqt/tree/main/.agents/skills/pm-config)，包括 `SKILL.md`、`references` 和 `assets`。
   - **支持文件附件**：把 [AI-CONFIG.md](AI-CONFIG.md) 和 [project-config.schema.json](project-config.schema.json) 一起交给 AI。
3. **复制下面的提示词给 AI。** 生成后记下 JSON 文件的位置。

> 请按我提供的 pm-config Skill 或 AI-CONFIG.md，为当前项目生成 pmc 可导入的 v1 配置。只读分析 README、构建文件和本机启动脚本，识别各服务的工作目录、端口、依赖、构建和启动命令。不确定的字段先问我。不要运行项目、联网、读取密钥或修改现有配置。请按 Schema 校验，把结果保存到项目外的下载目录，文件名为 pmc-project.json。若文件已存在，请另存新文件。最后告诉我文件路径和需要确认的项目。

4. **导入并启动。** 打开 pmc，选择「导入 / 备份 / 恢复 → 导入配置」，选中生成的 JSON。核对目录、端口和命令后确认导入。需要编译的服务先点「构建」，再点「启动」，到「实时日志中心」查看运行结果。

## 安装校验、示例与回退

1. 将 ZIP 解压到本机文件夹。可用 PowerShell 的 `Get-FileHash -Algorithm SHA256 .\pmc-Setup-0.3.7-x64.exe` 核对压缩包内 `SHA256SUMS.txt` 的安装包值。
2. 双击安装程序，选择目标路径。默认安装目录为 `%LOCALAPPDATA%\Programs\pmc`。升级前先从托盘退出 pmc 并备份配置，安装后核对窗口标题中的版本。
3. 打开「导入 / 备份 / 恢复」，可先导入 `examples/observe.json`，预览一个合成的观察服务。它观察本机端口，无启动命令。正常使用时，用本机项目的配置替换示例。
4. 把 [AI-CONFIG.md](AI-CONFIG.md) 给 AI，在目标项目目录打开会话，复制其中的提示词。将生成的 JSON 保存在 Git 工作区外，按文档校验、预览并导入。
5. 服务行「更多 → 编辑命令」可核对工作目录和参数。用普通「构建」生成产物。已启用 Maven 集成的服务可为本次构建选 1–8 个线程或沿用配置。用「启动」直接运行配置的现有产物。默认「重启」先停止旧进程再启动。打开「操作记录」查看总耗时，到日志中心查找「等待旧进程退出」和「启动进程至」查看分段耗时。
6. 若新配置有误，停止该服务，从「恢复备份」查看目标备份的预览并确认。恢复会整体替换有效项目和公共服务配置。保留原版本安装包可用于应用回退，旧版恢复时使用旧版兼容的备份。

详细字段和离线 Maven 使用方法见 [CONFIGURATION.md](CONFIGURATION.md)。源码许可见 `LICENSE`，第三方运行库与文本见 `licenses/THIRD-PARTY.txt` 和同目录许可文件。