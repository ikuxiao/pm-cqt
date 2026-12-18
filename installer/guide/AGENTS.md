# pmc 配置入口

pmc 是 Windows x64 本机开发服务管理器。此目录是安装目录。程序是 `pmc.exe`，人用说明是 `QuickStart.txt`，配置说明是 `CONFIGURATION.md`，JSON Schema 是 `project-config.schema.json`。

1. 读取配置说明、Schema 和 `examples/config`。从用户明确指定的工作区查找实际存在的启动入口、工作目录、构建命令、服务名和端口。路径采用 `C:/...` 格式。保留已有服务 ID。
2. 把普通项目写入应用数据目录的 `config/projects/<slug>/config.json`。共用数据库、Redis 等放入 `config/shared/config.json`。一项服务只登记一次。确认已有文件内容后再合并。
3. 以 `pmc.exe --check-config` 校验。需要隔离或使用自定义目录时追加 `--data-dir <目录>`。读取标准输出的 JSON 和退出码。文件加载和校验不会启动服务。用户可以在托盘重启管理端来加载修改。
4. 交付配置文件路径和校验结果，说明还需用户提供的本机路径或凭据。生成配置不需要执行其中的命令。使用本机已有的密钥注入或应用配置文件，清除准备分享的模板里的密钥。

安装包的样例采用合成路径。只使用用户授权的本机开发资源。

跨 PMC / PMG 生成或核对 v1 配置时，先读安装目录下的 `.agents/skills/pm-config/SKILL.md`。Java Maven 可选设置的示例和 Schema 放在该目录。
