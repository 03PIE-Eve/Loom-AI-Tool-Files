# Files 工作区面板

Files 通过 `WorkspaceBrowserPort` 提供目录树、内容检索和预览控件。UI 负责面板位置及视图交接，Session 管理工作区关联和本轮发送许可。LLM 网关只接收已经核准的模型输入。

面板通过同一 Files 实例的异步服务访问经过核验的工作区。每次应用有效范围时先撤销先前的请求，随后按面板状态展开目录。目录展示、文本预览、检索和媒体页分别管理请求。切换范围、关闭面板和卸载会撤销关联工作。完成回调由面板的 Qt 接收对象托管，面板同步析构前关闭回调调度。Files 的执行队列在插件退役前收敛。

面板向 UI 提交根目录变更、资料候选和目录选择，同时附带范围版本。选择附件只提交相对路径和已预览文件的摘要。Session 经 Files 重新读取并核对摘要，确认发送范围后才允许附件进入模型请求。CSV、TSV 表格视图、HTML、Office、文件写入和编辑留在后续扩展清单。

## 验收

按[本仓构建步骤](../README.md#build-and-test)验证服务和面板。联装时检查预览、检索和选取。更换根目录后必须拒绝旧结果，停用 Files 后要销毁面板并保留会话。确认只有经用户选择和批准的附件进入请求。

[Files 0.6 验收原始记录](https://github.com/03PIE-Eve/Loom-AI-Tool-Files/blob/7aba468dfa6ed3ec089cbaca9bccb7efb88dd869/docs/workspace-browser-design.md#files-06-验收)对应拆分前的测试夹具。联装时由[开始页安装测试](https://github.com/03PIE-Eve/Loom-AI-LLM/tree/main/tests/integration/start)使用两批独立构建的契约 9 包验证，不能将契约 8 发行件作为同契约升级的前一版本。`start.file_panel` 覆盖面板归属、预览和单独授权。`start.file_reattach` 连续挂卸 200 次再核对发送次数。`start.files_upgrade` 核对审阅后变更被拒绝、重启生效、卸载、重新安装原包及历史保留。
