# pmc 远程服务管理

pmc 和 pmg 使用远程服务协议 v1。两边都可作控制端或节点。每个节点只执行本机项目已登记的启动、停止和重启。构建、项目批量操作、配置编辑和终止外部监听进程都留在本机界面。

## 配对

1. 节点与控制端分别生成身份，跨机使用不同密钥。在节点证书中填写控制端访问时使用的私网 IP 或 DNS 名称作为 SAN。以下示例使用回环。可以使用 pmg 自带的证书工具生成双方通用的身份。

   ```powershell
   .\pmg-agent.exe identity --dir "$nodeRoot\identity" --name test-node --san 127.0.0.1
   .\pmg-agent.exe identity --dir "$desktopRoot\identity" --name test-controller --san 127.0.0.1
   .\pmg-agent.exe fingerprint --cert "$nodeRoot\identity\cert.pem"
   .\pmg-agent.exe fingerprint --cert "$desktopRoot\identity\cert.pem"
   ```

   通过独立可信渠道比对完整 SHA-256 指纹。把公开证书各自复制为节点的 `controller.pem` 和控制端的 `node.pem`。私钥保留在其所属机器的受保护目录中。证书需有 `serverAuth` 或 `clientAuth` 的对应扩展密钥用途和有效期。使用同一身份双向连接时，两种用途都需要。

2. 在节点的当前数据目录运行配置检查。在结果的 `workspaces` 中找到工作区目录 slug 及其 `revision`。授权键使用该工作区内服务配置的原始 `id`。公共服务和旧版单文件中缺少项目目录 slug 的工作区不发布。

   ```powershell
   $check = Start-Process .\pmc.exe -ArgumentList @('--data-dir', ('"' + $nodeRoot + '"'), '--check-config') `
       -RedirectStandardOutput "$nodeRoot\check.json" -Wait -PassThru
   if ($check.ExitCode -ne 0) { throw "pmc configuration check failed: $($check.ExitCode)" }
   (Get-Content "$nodeRoot\check.json" -Raw | ConvertFrom-Json).workspaces
   ```

3. 在节点数据根创建 `listener.json`。替换示例修订号、服务 ID 和到期时间。相对 PEM 路径从 JSON 所在的数据根解析。跨机时使用明示的私网 IP 和固定端口，并由节点管理员配置相应防火墙规则。监听默认关闭。回环的端口 `0` 会选择未用端口。

   ```json
   {
     "address": "127.0.0.1:0",
     "certificate": "identity/cert.pem",
     "privateKey": "identity/key.pem",
     "peers": [{
       "certificate": "controller.pem",
       "expires": "2027-01-31T00:00:00Z",
       "workspaces": {"demo":{"revision":123,"services":{"api":["view","logs","start","stop","restart"]}}}
     }]
   }
   ```

4. 在节点界面选择「远程服务管理」→「启动监听」，读取实际绑定地址。也可用 `pmc.exe --data-dir <目录> --listen` 打开界面并主动启动监听。Windows 桌面会话下可显式运行 `pmc.exe --data-dir <目录> --server`，正常启动时主窗口保持收起，标准输出可重定向以读取绑定地址。在托盘打开窗口可停止监听或退出管理端。`--server` 复用同一全机实例锁，它是桌面程序启动参数。

5. 在控制端数据根创建 `connections.json`，填入节点显示的端口和与节点 SAN 一致的主机名。

   ```json
   {"targets":[{"id":"demo-node","name":"合成测试节点","url":"https://127.0.0.1:52123","serverCertificate":"node.pem","certificate":"identity/cert.pem","privateKey":"identity/key.pem"}]}
   ```

6. 在控制端选择「远程服务管理」→「重读连接配置」→选择目标→「连接」。选择授权工作区和服务，可查看端口、PID、观测时间和可用动作。请求已接受时会显示任务 ID。选择「读取所选服务日志」分页查看最新授权日志。网络中断时保留最近观测，恢复连接后继续查询任务。提交结果不明确时，「重试同一任务」沿用同一幂等键。重新读取连接配置会重置客户端会话。

## 授权和运行方式

- `view` 控制状态可见性，`logs` 独立授权。只有批准的服务和动作可以运行。未获授权的项目、服务和任务不会发布在列表中。mTLS 固定对端叶证书指纹，并校验证书用途、有效期和节点 SAN。
- 本机重载或编辑改变工作区修订时，旧批准立即失效。节点确认变化后更新 `listener.json`，停止并重新启动监听以应用授权。停止监听关闭连接，已接收的任务继续执行。节点进程重启后，无法确认的旧任务标记为 `interrupted`，不会重放。
- 每台机器沿用 pmc/LocalPulse 共同的单实例锁。升级继承 `%LOCALAPPDATA%\LocalPulse` 中的配置、日志和构建记录。远程任务另保存在 `pmc-remote-tasks.json`。终态任务与幂等键保留约 24 小时。
- 节点在本机操作进行中、服务端口冲突或外部进程占用时可拒绝远程请求。远程日志返回有限条目，隐去内部诊断内容以及可识别的凭据和路径。只向获准查看服务输出的设备授予日志权限。
- 私钥、受信配置、真实任务记录和项目配置均由本机管理员保管。发布包中的项目配置和文档仅含示例。
