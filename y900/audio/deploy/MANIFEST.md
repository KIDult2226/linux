# TB522FU 原厂忠实音频内核包(loom10 主机候选)

> 更新（2026-12-25，`y900/audio-chains` 分支）：后续增量已实现 SP_RX VMAX
> setParam/getParam 桥接、只读回显探针与 Q16.16 offset 验证；本文以下内容为早期
> 包快照，VMAX “尚未实现”的限制仅适用于该历史包。最新状态与实机探针证据见
> `../README.md` 和 `../VMAX-Q16-EVIDENCE.md`。

目标内核:`7.4.0-rc7-tb522fu-loom10`(构建源 `R/loom10/merged`,artifact `R/loom10/artifact/Module.symvers`)。
状态:**仅主机编译/静态验证,未部署到平板,未实机验收。**

## 包内容
- `kernel/snd-q6apm.ko`:loom9 自定义 q6apm(含 SKT OOB、SP companion/VI、原厂反馈会话)按 loom10 源码重编译。
  - 新增/修补:接受 `iir_mbdrc_enable=0` 时 MBDRC 模块显式旁路(`audioreach.c`/`aw_pair.c`),以匹配原厂 LL GSL。
- `kernel/q6apm-dai.ko`:保留 8ch/S32 VI capture 前端;新增模块参数 `pcm_bound`(默认 `true`)以允许关闭旧的 3/32 PCM bound + 100 Hz HP。
- `kernel/snd-soc-aw88461.ko`:基于 `aw-monitor` GPL monitor 核心 + 共享 TDM slot 修补(patch 0002);ACF `MONITOR` 温度/VBAT 降额会写 ipeak/增益;`VMAX` 走显式 `aw88461_dsp_write_vmax()` sink(内核 builder no-op;原厂 PAL 另有 setParam 写 SP_RX,本驱动未实现 PAL 路径,见 REPORT 第二轮)。
- `kernel/snd-soc-sc8280xp.ko`:loom10 `sc8280xp.c` + patch 0003,允许 `SECONDARY_TDM_TX_0` 8ch/32-bit VI capture。
- `kernel/tb522fu_vi.ko`:预冷插 DT overlay;已用 `fdtoverlay` 验证可叠加到当前 loom10 `acm.dtb`(生成 `vi-feedback-dai-link`/`dai@29`)。
- `firmware/TB522FU-skt-tplg.bin`:在 `sp-playback` 图基础上换成 LL 的 Mojito 11052 B payload,并加入原厂 volume control 实例 0x4057(`device40.vol_ctrl1`);保留 `device40.mbdrc1`(由选项关闭)、`device40.sp_rx`、`device41.sp_tx`。26,184 B、24 widget;与 `speaker198` 的 loom9 25,380 B 包相比,原 23 widget 中仅 `device40.skt` 的 266 字节不同。
- `firmware/aw88461_acf.bin`:原厂 ACF `6cfebc68...`(6 HDR_REG + 6 MONITOR)。
- `firmware/vi.dtbo`:生成 `tb522fu_vi.ko` 的 overlay,供静态校验。
- `modprobe.d/80-tb522fu-stock.conf`:目标 stock 配置(`iir_mbdrc_enable=0`, `pcm_bound=0`, `monitor=1`)。
- `modprobe.d/80-tb522fu-guarded.conf`:首次上机保守配置(`pcm_bound=1`,其余同上)。
- `src/`, `evidence/`:可复现源码与测试记录。

## 关键来源
- SKT payload:`R/adsp-module-inventory/q6apm-ready/music/work/lowlatency.bin` 的 11052 B `Mojito`(`f47e5b66...`)。
- ACDB/SP:`sp-bank.bin` 32712 B `b086e43f...`, `sp-re.bin` 48 B `c84c1bb5...`, ACDB companion `0xb0000002`/`0xb00000d5`。
- DAX/用户态:`R/cp91/fx-reverse/stockdax/` 与 `R/cp91/fx-reverse/stock/`。
- Awinic monitor:`R/aw-monitor/` GPL 测试 `ALL PASS`(ACF dump 一致、2 组 1854 cases 降额、safety/negative tests 全过)。

## 第二轮增量
- 拓扑新增原厂 `MODULE_ID_VOL_CTRL` 实例 0x4057(`device40.vol_ctrl1`,位于 SKT 与 MFC2 之间);`audioreach.c` 发送 `PARAM_ID_VOL_CTRL_MASTER_GAIN=0x2000`。新拓扑 26,184 B,`c6bcf812...`,24 widget;旧 23 widget 除 SKT Mojito 外配置不变。
- `snd-q6apm.ko` 更新为 `f5add4c6...`(SAL/SPLITTER 支持);`snd-soc-aw88461.ko` 增加显式 `aw88461_dsp_write_vmax()` sink,对齐反汇编证实的内核 no-op 消息路径,更新为 `dd60efe6...`;原厂 PAL setParam VMAX 路径仍未实现。
- 主图 limiter 0x40cf 在原厂 GSL 中 `enable_lim=0`、MSIIR 0x40e6 `PARAM_ID_MODULE_ENABLE=0`;活跃 limiter 在 companion 0x4012。sync 0x40d0、未知 0x45b4(0x0700105b)仍需 companion/图重建,未凭空插入。

## 第三轮增量
- `firmware/experimental/TB522FU-stock-ll-prot-iir-tplg.bin`(26,756 B,`b90d3952...`):在 MFC2 与 SP_RX 之间加入原厂 SAL limiter 0x4012,携带 ACDB 完整 36 B limiter 配置;`audioreach.c` SAL 分支在 `module->data` 存在时原样发送 opaque config。主 `firmware/TB522FU-skt-tplg.bin` 仍保留仅 volume 的 26,184 B 版本,待上机先验证后再择机切换。
- `snd-q6apm.ko` 更新为 `f5add4c6...`(SAL/SPLITTER 支持)。
- `firmware/experimental/TB522FU-stock-ll-full-iir-tplg.bin`(28,256 B,`4b14abf6...`):完整 companion 候选 SAL 0x4012 -> logger 0x4617 -> SP_RX 0x49fb -> SPLITTER 0x418e -> logger 0x4007 -> TDM_SINK 0x49f6(splitter 104 B opaque config);sync 0x40d0 与 0x45b4 仍未接入。
- StockDAX ARM64 profile pack:`stockdax/pack/{landscape,portrait,game}` + user service + `switch-stockdax-profile.sh` 已生成并通过 SHA 校验;未部署。

## 已知限制
1. 拓扑仍沿用旧的 `sp-playback` 图(含 MFC3/MBDRC/MFC1/MFC2/SKT/SP_RX/SP_TX,本轮已加入原厂 `MODULE_ID_VOL_CTRL` 0x4057/`device40.vol_ctrl1`);原厂主图 limiter 0x40cf 与 MSIIR 0x40e6 在 GSL 捕获中均显式旁路,尚未补为禁用占位模块;活跃 limiter 在 companion 0x4012,sync 0x40d0 与未知 0x45b4 仍未重建。
2. Awinic `VMAX`:原厂内核 `aw882xx_dlkm.ko` builder 为 no-op,但用户态 `libar-pal.so` 通过 `<pcm> setParam/getParam` 写 SP_RX;Linux 尚未实现 PAL VMAX/CALI_RE 路径。当前 sink 仅对齐内核 no-op,未写 VMAX;`ipeak`/增益降额仍执行。
3. 未合入旧 `speaker_group.h` 的 Linux 自定义 767/1023 组保护;本包使用 ACF monitor 降额 + ADSP SP_RX/TX;Q6APM 的 `tb522fu_sp_notify` 为可选符号,缺失时不会阻塞音频。
4. 无平板连接/未部署;必须按 `DEPLOY.md` 在安全窗口先备份、先 `guarded` 启动并验证 `speaker_entry`/`aw_feedback`/六路反馈与低电平播放,再决定 `stock`(`pcm_bound=0`)。
