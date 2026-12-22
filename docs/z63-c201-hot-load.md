# Z6III C2.01 插件热加载设计

## 目标与范围

相机运行中，用户可以在扩展功能菜单里打开、关闭或重新加载 `.wlm` 插件，不必重启。
开关只登记菜单并锁存请求，设置工作线程（settings worker）在空闲窗口读取卡、校验包、
启停插件 worker 并回收内存；菜单线程不等待卡 I/O。

本机制只热替换 EL0 `.wlm` 插件，**Port 本身不热替换**（见文末）。开机自动就绪由
boot-ready 路径负责，两条路径共用 worker 表、`fx_z63_hot_*` 接口和 DIAG 字段，
互不另建一套生命周期。

不写 Flash、NOR、NAND 或 NVM，不刷固件；APP_READY 之前的初始化路径不执行热加载卡 I/O。

## 用户入口与接口

| 入口 | 行为 |
|---|---|
| 扩展功能页里的功能开关 | `fx_z63_fenestra_gate_set_feature()` 校验忙门禁后更新门禁，arm 时锁存加载请求，关闭时进入 1 秒停用宽限期 |
| 扩展功能页第 9 行“重新加载插件” | 对当前运行中的插件逐个先校验再停用并重新加载，覆盖卡上文件被替换后的场景 |
| `fx_z63_hot_request(port, op, feature)` | 供 USB DevTool 预留的运行期入口，支持 `LOAD`、`RELOAD`、`RELOAD_ALL`；目前没有新增 FDBG opcode，后续由 DevTool 写入完成后调用 |
| `fx_z63_hot_busy(port)` | 只读忙门禁，供菜单、DebugBridge 和设置线程共用 |
| `fx_z63_hot_tick(port)` | 只能由设置维护线程调用；负责宽限期到期停用、回收 parked worker、校验和加载 |
| `fx_z63_hot_snapshot(port, out)` | 只读生命周期计数与内存/worker 状态，写入 DIAG |

## worker 生命周期与内存回收

stock RTOS 没有经过验证的任务删除/退出原语，因此每个 worker 槽位对应一个常驻
carrier task 和自己的 8 KiB carrier 栈。第一次使用槽位时创建 carrier，此后插件卸载
只释放插件自己的资源，carrier task、carrier 栈和槽位剩余常驻内存不随插件事务增长。
首次加载前后的常驻差值就是这一个固定槽位开销，20 轮以后不再增加。

一次加载为插件分配 worker 记录、session/scope 块（包含 EL0 镜像、原生/用户栈和
scope 数据），并占用堆预算。worker 在 scope 内的栈上运行插件；正常收到停止请求后，
它执行 `finish()`：`fx_service_stop()` 经 `fx_platform_stop()` 撤销该插件登记的每一个
hook、device 和 provider lease，并恢复原文（与开机回滚走同一套登记，不复制一套），
然后关闭 session，切回 carrier 栈并发布 `parked`。

只有同时满足 `parked && phase == STOPPED && result == FX_OK` 时，
`fx_z63_worker_reclaim()` 才清除 owner/menu 绑定并释放 scope 与 worker 记录、
扣回堆预算。`fx_z63_worker_needs_reboot()` 的插件（fault/结果非 OK）不释放：
无法证明 hook、回调或续体不再引用它的镜像，因此保留内存和登记，DIAG `hot_reboot`
计数加一，该功能在本次开机内保持不可用，必须重启。

关闭功能在开机映射时如果没有启动 worker，只保留 catalog 菜单登记，不占 worker
运行内存；其包名由启动期读取卡上同名 `.manifest.json` 与 Port catalog 的 id/
package/provider 规则唯一匹配。匹配有歧义时映射为空并退回旧的启动路径。

FAT32 上 stock `directory_next` 只在 raw[0..12] 返回带点的 8.3 短名（如
`FALSEC~1.JSO`），不暴露 LFN，长名路径在 `open()` 也可能直接被拒。manifest 查找
因此先尝试长名直开；失败后枚举目录里的 `.jso/.json` 候选，按 stem 的 6 字符别名
前缀过滤，再打开候选 JSON 并用其中的 `file` 字段确认归属，最后校验 schema、
version 与 SHA-256。别名编号由卡上文件系统决定（`~1`、`~2`…），身份以 JSON 声明
为准，不依赖固定编号。

## 忙门禁与安全

`fx_z63_hot_busy()` 在任何启停/校验前检查，并返回 `FX_Z63_HOT_ERR_NOT_READY` 或
`FX_Z63_HOT_ERR_BUSY`：

- 未到 APP_READY、卡未挂载、媒体已移除、启动中止、模块准入关闭或选定关卡片：拒绝。
- 设置关闭、清理已占用、调试桥锁、catalog/fn3/RAW/视频/色彩/资源锁、照片与照片增强锁、
  route-b buffer、预捕获占用：拒绝。
- 录像忙（`fx_z63_item51_record_busy`）、录像请求/绑定中：拒绝。
- `fx_z63_fenestra_gate_set_master/set_feature/restore_factory` 与 DebugBridge 的 gate
  设置在顶层同样先过忙门禁，避免门禁已改而 worker 稍后才加载/卸载。

已知边界：静帧连拍没有在当前 C2.01 代码中找到经过验证的独立 stock busy 位；
`photo.lock`、`photo_enhance.lock`、route-b 和预捕获占用是现有的保守信号，不能把
它们声称为覆盖了全部连拍工况。连拍路径如需热加载验收，必须先补可靠的读侧信号。
拔卡/启动中止时模块准入关闭，热加载不再开始；worker 自己的轮询观察到准入关闭后
正常 finish，随后由设置线程回收。

## 加载、停用、替换与回滚边界

- 打开功能：先通过忙门禁，再走门禁 arm 和 `hot_latch_load`；后台一次只允许一个
  flight，worker 未进入、发生 fault 或共享等待预算超时会记录失败，不阻塞菜单线程。
- 关闭功能：先给 1 秒宽限期（worker 空闲轮询上限为 100 ms，约十个轮询周期）让插件观察门禁并自己写回/恢复配置，随后请求停止；
  parking 和释放发生在之后的维护 tick。
- 替换功能（单功能 RELOAD 或 RELOAD_ALL）：先对卡上新包执行 manifest/包完整性/
  哈希/版本与 ABI 校验；校验失败的包**不停旧副本**，旧插件继续运行，失败计数与
  `last_rc` 写入 DIAG。校验通过的包才停旧、parking、回收，再从卡上加载新文件。
- 运行期初始化失败的边界：当前实现没有在 RAM 中保留旧包镜像，也没有卡上原子备份。
  校验通过后旧副本已经停止并回收；若新副本在 EL0 初始化阶段 fault，它按安全规则
  标记为 `needs_reboot` 且不释放，不会自动恢复旧副本。校验失败保留旧插件是已覆盖
  的回滚路径；“初始化失败后自动换回旧包”仍未实现，后续需要内存中保留旧包或卡上
  双槽包，并在故障门禁证明可用后再启用。

## 内存碎片口径

`FxZ63HotSnapshot` 报告：

- `loads / stops / reclaims / failed / last_rc`：本 Boot 的累计结果；
- `heap_reserved`：插件 worker 占用并计入预算的字节数；
- `workers / stopping / parked / needs_reboot / flight`：worker 表状态；
- `fx_z63_hot_probe_max_free(limit)`：空闲间隙在 worker 加载后临时申请并立即释放
  一个不超过 `limit` 的块，报告当前仍能申请到的最大块，用于观察最大可用块是否下降。
  该函数只给诊断/QEMU 使用，不在菜单路径调用。

## Port 不热替换的原因

Port 是固定在 EL1 的启动期镜像，包含绝对地址/重定位结果、页表与 RX 映射、向量和
立即数/跳转 trampoline 补丁，以及针对 stock 前像的校验。热替换 Port 需要在所有核
和中断静默后卸载 stock 与 Port 双子，撤销并重建页表/trampoline/延续点，再重新做
前像校验；stock RTOS 侧没有公开且经过验证的全核 quiesce/RX remap/Port 卸载协议。
做不到这些就无法证明旧 Port 的 hook、任务或回调不再被进入，因此 Port 仍只在
停机/重启时切换，运行期 fail-closed。

## 诊断与真机确认字段

DIAG.TXT 新增：

- `hot=loads:stops:reclaims:failed:last_rc`：该次开机内热生命周期累计；20 轮正常
  启停后期望加载/停用/回收均增长，`failed=0`。
- `hot_reboot=N`：需要重启才能释放的 fault worker 数；正常应为 0。
- 既有 `heap_reserved=`、`worker_count=`、`media_removed=`、`card_io_rejected=`
  用于确认内存回到基线、关闭功能没占 worker、拔卡拒绝卡 I/O。

真机验收时要同时在打开/关闭/重新加载后看 DIAG 的 `hot=` 和 `hot_reboot=`，
并在录像、写卡、连拍和关机中尝试开启/关闭，确认返回拒绝且 DIAG 不出现新增
`hot_reboot` 或异常卡 I/O。QEMU 通过不等于真机可用；本设计不包含真机写 Flash 或
刷固件步骤。
