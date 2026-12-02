# Q24 状态更新与扫描

提交 `186abccb4a9787f5362f045fd553e3cc1cf64009` 在 Q20 上完整合入原有五份文件，包括 D3D9 原地修改的标脏修复。七个 setter 识别相同有效状态；干净纹理及顶点路径跳过扫描；顶点槽用 bitset 保留首次出现顺序。减少重复状态工作，FPS 未测。[源码与全部验收](qualification.json)

整合后的 ARM64、ARM64EC、x86 完整目标均构建签名，Windows 契约各输出 89 条通过记录。原 21 项 setter、36 项 D3D9 和 2,400 组顶点 CPU 对照的对应源码哈希一致。干净/无关脏位的顶点输入元素访问由 14,952 次降到 0 次。[CPU 与构建回执](qualification.json)

实机 boot 114768 在一次性许可下通过五个客户端。ARM64、x64、ARM64EC 的稀疏/重复 7、2、7 顶点槽、重复绑定、变化、空值及重置都完成像素回读。x86 验证 D3D9 原地 scissor、相反剔除及恢复后的内容，并复验私有 D3D11 绘图。实际模块路径及完整哈希均记录，五个进程正常退出，DWM/Explorer 存活。[实机明细](hardware.json)

已恢复日用 B0 到 boot 114945，Code 0、永久许可、八项组件、101 个文件与原动态频率策略通过核对。临时任务和目录已归档清理。下一项 Q21。[恢复清理](cleanup.json) · [工作队列](</Users/rujian/Documents/Codex/switch-gm20b-perf-evidence-20261127/followup-20261128/NEXT_QUEUE.md>)
