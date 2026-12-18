# 上机验收清单(guarded 首启)

在获授权的 guarded reboot 窗口执行;脚本不自动重启,不修改音量/DT/UCM。先在板端以 root 运行:

```bash
cd /var/lib/tb522fu/vi-stock-<timestamp>
sha256sum --strict -c <package>/SHA256SUMS
bash <package>/scripts/board-verify.sh <package>
bash <package>/scripts/board-acceptance.sh --profile guarded
```

## 1. 启动与模块
- `uname -r` = `7.4.0-rc7-tb522fu-loom10`;`/etc/y900-arch-root` 为 `lenovo-tb522fu`。
- 五个模块 name/vermagic/depends 与包一致;无 `snd_q6apm`/`snd_soc_aw88461` 加载失败。
- `/proc/device-tree/sound/vi-feedback-dai-link` 存在;`tb522fu_vi.ko` 已加载。
- `modprobe -c` 显示 `options snd_q6apm iir_mbdrc_enable=0`, `options q6apm_dai pcm_bound=1`(guarded), `options snd_soc_aw88461 monitor=1`。
- 固件 SHA:`TB522FU-skt-tplg.bin` 2333dcb8...,`aw88461_acf.bin` 6cfebc68...。

## 2. 启动日志关键行
- `SKTune graph=40 iid=... bytes=11120 rc=0`
- `MBDRC graph=40 iid=0x4017 enabled=0 rc=0`
- `AW pair configured bytes=32712 rc=0`
- 无 `speaker preflight` 失败、`aw_feedback` 长期非 idle、`SP` 错误或 `monitor disabled after error`。
- 六颗 AW88461 均绑定;`Spkr0..5 Playback Volume` 仍为 767(本包不动音量上限)。

## 3. 低电平播放(需 `--allow-play`)
- 脚本生成 -30/-40 dBFS 低电平短音,经默认内放/StockDAX 路径播放 1 秒;不得使用满幅、长时或热源测试。
- 播放期间六路使能/反馈出现且结束后回到 idle/off;无 fault/掉电;温度/电流不持续异常。
- 记录 `aw_feedback`、`/sys/bus/aprbus/devices/*/` 对应属性、`journalctl -k -b` 与 `amixer -c TB522FU` 快照。
- 若任何检查失败:立即停止播放,按 `ROLLBACK.md` / `scripts/rollback-stock.sh` 回滚,不要尝试 stock 配置。

## 4. guarded -> stock 切换(仅在 guarded 全通过后)
- 将 `/etc/modprobe.d/80-tb522fu-guarded.conf` 换成 `80-tb522fu-stock.conf`(`pcm_bound=0`)并重启。
- 重新执行 `board-verify.sh` 与 `--profile stock`;重点确认低电平播放仍安全、无保护错误;在此之前不要直接使用 stock 候选做长时间大音量播放。
- 实验完整 companion 固件 `firmware/experimental/TB522FU-stock-ll-full-iir-tplg.bin` 仅在上述验证通过后另行评估替换主固件,并保留回滚。

## 5. StockDAX 用户态验收(独立于内核包)
- 将 `stockdax/pack` 安装到用户目录并启动 `y900-stockdax.service`;先用 `landscape` pack,确认默认内放路由和音量不变。
- 对照现有 Studio 2 做低电平/中电平 A/B,检查无爆音/削波、无持续高增益,记录 profile hash;再按需用 `switch-stockdax-profile.sh portrait|game` 验证切换与回退。
- 未获用户确认前不覆盖现有 `y900-studio2` 配置,保留原服务可回切。
