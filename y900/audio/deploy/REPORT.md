# loom10 原厂 DSP 链移植报告(主机候选,未部署)

> 更新（2026-12-25，`y900/audio-chains` 分支）：SP_RX VMAX 桥接/回读探针已实现并在
> Y900 实测；Q16.16 offset 证据见 `../VMAX-Q16-EVIDENCE.md`。本文以下为早期移植
> 快照，其中“VMAX 尚未实现 PAL 路径”仅为历史状态。

## 目标与边界
把原厂 Android LL 内放链中缺失的 **Awinic Mojito SKT + SP_RX/SP_TX companion 图 + Awinic ACF MONITOR** 恢复到当前 `7.4.0-rc7-tb522fu-loom10`。仅主机编译/静态验证,未修改平板。

## 构建基线
- 内核源码:`R/loom10/merged`(7.4.0-rc7,与 `linux-loom10-update` q6apm/aw88461 文件哈希一致)。
- `Module.symvers`: `R/loom10/artifact/Module.symvers`(`7da9e88b...`);`kernel-out` 由 `merged/y900/loom10.config` + `LOCALVERSION=-loom10` 准备。
- 所有候选模块 vermagic:`7.4.0-rc7-tb522fu-loom10 SMP preempt mod_unload aarch64`;undefined symbols 对 `Module.symvers` + 候选模块导出**无缺失**;name/depends 与基线一致。

## 拓扑
- 源:`R/adsp-module-inventory/sp-playback/TB522FU.m4`(含 SKT、SP_RX、SP_TX、可选 MFC3+MBDRC),include `R/aw-transport/vi-capture/topology` 与 `mbdrc-stereo/topology`。
- SKT bank 改为 `R/adsp-module-inventory/q6apm-ready/music/work/lowlatency.bin` 的 **Mojito** 11052 B(`f47e5b66...`,配置块 11120 B,实例 0x6103);原 looms 包使用 deep `SKTune` `642c...`。
- 产物 `TB522FU-stock-ll-iir-tplg.bin`(25,380 B,`f2ffdc98...`):与 `speaker198/package/TB522FU-skt-tplg.bin` 23 个 widget 完全相同,仅 `device40.skt` 的 266 字节不同;保留 `device40.mbdrc1`(驱动以 `iir_mbdrc_enable=0` 显式旁路)、`device40.sp_rx`、`device41.sp_tx`。
- 无 MBDRC 变体 `TB522FU-stock-ll-tplg.bin`(23,740 B,`28cd90f5...`)仅作参考;旧 q6apm 会话需要 MBDRC 实例做 preflight,不用于本包。

## 内核模块
| 文件 | SHA-256 | 修改/用途 |
|---|---|---|
| `snd-q6apm.ko` | `4335d187...` | loom9 自定义 q6apm(含 `skt_stereo_send_oob`、`aw_pair`、SP/VI 会话、图生命周期)按 loom10 重建;`aw_pair` 接受 `iir_mbdrc_enable=0` 的 MBDRC enable=0;`audioreach_tplg_init` 在 TB522FU 上加载 `TB522FU-skt-tplg.bin` |
| `q6apm-dai.ko` | `fd1de84a...` | 保留 8ch/S32 VI capture;新增 `pcm_bound` 参数(默认 1);为 0 时直接拷贝原始 S16 stereo 到 DSP buffer,不施加旧 3/32 衰减/100 Hz HP |
| `snd-soc-aw88461.ko` | `e57c55eb...` | `aw-monitor` GPL monitor 核心 + 共享 TDM slot patch(0002);MONITOR 温度/VBAT 写 ipeak/增益,VMAX 仅日志 |
| `snd-soc-sc8280xp.ko` | `3849f1e3...` | loom10 源码 + patch 0003(`SECONDARY_TDM_TX_0` 8ch/32-bit) |
| `tb522fu_vi.ko` | `e7108184...` | 预冷插 DT overlay;`vi.dtbo` 已用 `fdtoverlay` 对 loom10 `artifact/sm8750-lenovo-y900-acm.dtb` 成功叠加,生成 `vi-feedback-dai-link`/`dai@29` |

## Awinic MONITOR
- `aw-monitor` 测试已重跑:ACF dump 一致、2 组 1854 个降额向量均 0 mismatch、safety/negative tests `ALL PASS`。
- 本驱动写 **ipeak / 增益降额**;`VMAX` 走显式 `aw88461_dsp_write_vmax()` sink(见第二轮增量:原厂内核模块 no-op;用户态 PAL 另有 setParam 路径,本驱动尚未实现);未合入 loom7 的 `speaker_group.h` 自定义组保护(其依赖 `tb522fu_sp_notify`,在本包中为可选符号;缺失不阻塞 q6apm/SP 会话)。

## 第二轮增量(本轮)
- **volume control 已补入**:`TB522FU-vol.m4` 增加 `MODULE_ID_VOL_CTRL`(0x0700101b)实例 0x4057,位于 SKT 与 8ch MFC 之间;`q6apm/audioreach.h` 增加模块 ID,`audioreach_set_media_format` 增加 `MODULE_ID_VOL_CTRL` 分支,调用现有 `audioreach_gain_set_vol_ctrl()` 发送原厂默认 master gain `0x2000`(1.0)。生成 `TB522FU-stock-ll-vol-iir-tplg.bin`(26,184 B,`c6bcf812...`,24 widget;原 23 widget + `device40.vol_ctrl1`),静态 `alsatplg`/`check_topology`/模块差异校验通过。包内 `firmware/TB522FU-skt-tplg.bin` 已切为此版本;`q6apm/snd-q6apm.ko` 本轮更新为 `f5add4c6...`(含 SAL/SPLITTER 支持)。
- **limiter/MSIIR 核查**:原厂 LL 主图 `0x40cf` SAL 的 `PARAM_ID_SAL_LIMITER_ENABLE=0`(Disable_always),`0x40e6` MSIIR `PARAM_ID_MODULE_ENABLE=0`;两者在捕获的 LL 调用里均显式旁路,并非可闻模块。原厂活跃的 limiter 在 companion `b0000002` 的实例 0x4012,需要重建 companion 图;sync `0x40d0` 与 `0x45b4`(module 0x0700105b)的拓扑角色/模板仍未确认,未做猜测性插入。
- **Awinic VMAX 核查(仅内核模块;更正早先表述)**:反汇编原厂 `aw882xx_dlkm.ko` 的 `aw882xx_dsp_write_vmax` -> `aw882xx_dsp_write_dsp_msg` / `aw_write_msg_to_dsp_v_1_0_0_0` 证实**该内核模块没有 AFE/APR/regmap/DSP transport**,v0/v1 只 kmalloc、填消息、checksum、mutex、kfree 并返回 0。`aw88461` 已改为显式 `aw88461_dsp_write_vmax()` sink,记录一次请求并继续保留 ipeak/增益降额,不做猜测性 DSP 寄存器写入;模块 `snd-soc-aw88461.ko` 重编为 `dd60efe6...`。**但 CP43/CP44 对 `libar-pal.so` 的分析证实原厂用户态 PAL 监控线程通过 `<pcm> setParam/getParam`(tag c0000029 → SP_RX 0x49fb)写六通道 VMAX/CALI_RE;Linux 尚未实现该 PAL/setParam 路径,VMAX 仍是未完成缺口,不能算结案。**

## 第三轮增量(未部署)
- **SAL limiter 保护路径候选**:`TB522FU-prot.m4` 在 MFC2 与 SP_RX 之间插入原厂 companion limiter `MODULE_ID_SAL` 0x07001010 实例 0x4012,按 ACDB `b0000002/0x4012` 的完整 36 B `0x08001050` 与 `0x08001016=0xffffffff`、`0x0800101e=1`、`0x08001047=0x01002100` 生成 112 B opaque module config;`audioreach.c` 的 SAL 分支在 `module->data` 存在时原样 `SET_CFG`。生成 `TB522FU-stock-ll-prot-iir-tplg.bin`(26,756 B,`b90d3952...`,含 `device40.sal1`),`alsatplg`/`check_topology`/SAL payload 校验通过;作为 `package/firmware/experimental/` 候选保留,主 `firmware/TB522FU-skt-tplg.bin` 仍为体积更小、仅 volume 的版本,待上机验证后再切换。`snd-q6apm.ko` 为 `f5add4c6...`(SAL+SPLITTER 支持)。
- **完整 companion 保护链候选**:`TB522FU-full.m4` 进一步接入 stock 链 `SAL 0x4012 -> logger 0x4617 -> SP_RX 0x49fb -> SPLITTER 0x418e -> logger 0x4007 -> TDM_SINK 0x49f6`;`audioreach.h/c` 增加 `MODULE_ID_SPLITTER` 并发送 104 B splitter opaque config,logger 使用 stock log code/tap tokens。生成 `TB522FU-stock-ll-full-iir-tplg.bin`(28,256 B,`4b14abf6...`,26 widget);`alsatplg`/`check_topology`/SAL+splitter payload 校验通过;作为 `package/firmware/experimental/` 候选保留,主包固件仍为 volume-only 版本,待上机验证后再切换。sync 0x40d0 与 0x45b4(0x0700105b)仍未接入(前者在主图 limiter 关闭路径,后者语义未知)。
- **StockDAX ARM64 profile pack**:`stockdax/pack/{landscape,portrait,game}` 已生成并校验 SHA(`landscape/Music`、`portrait/Music`、`game/game`),附 `y900-stockdax.service` 与 `switch-stockdax-profile.sh`;未部署。

## 验证与限制
- `verify_package.py`:SHA、模块 name/vermagic/depends/未定义符号、拓扑全模块配置对比、Mojito 内容、DT overlay、ACF 与 monitor 测试全部通过(`package/evidence/verify-package.json`)。
- 旧 `q6apm-dai` 的 `pcm_bound` 默认仍为 1;包内 `80-tb522fu-stock.conf` 设为 0,`80-tb522fu-guarded.conf` 保留 1 供首次上机验证。
- **未部署**:平板未加载这些模块/拓扑;需先按 `package/DEPLOY.md` 备份,首次用 guarded,验证 `SKTune graph=40 ... bytes=11120 rc=0`、`MBDRC ... enabled=0 rc=0`、`AW pair configured ... rc=0`、`aw_feedback`/低电平播放,再切 stock。
- 更新后的包拓扑已含 volume control;limiter/MSIIR 在原厂 LL 中为禁用/旁路,活跃 limiter 在 companion 0x4012、sync/0x45b4 尚未重建;这些是结构/保护层剩余项,不是已证实可闻缺口。VMAX 结论见上。
- **Graph-open 修复**: 第一/二次 guarded 窗口的 `No graph found with id 40` 并非 graph 40 缺失;DSP 先报 `APM_CMD_GRAPH_OPEN` error 18,因为 `device40.skt_tuples` 仍把 DST_INSTANCE_ID 写成 MFC2 `0x6101`,而新插入的 `device40.vol_ctrl1` 也指向 `0x6101:2`。已把 SKT 的 DST_INSTANCE_ID 改为 `0x4057`(vol_ctrl),并在 `verify_package.py` 增加唯一目标端口检查;主拓扑 `c6bcf812...`,SAL `b90d3952...`,full `4b14abf6...`。
