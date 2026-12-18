# 回滚

本包未改分区、bootloader 或原始备份。回滚只恢复运行内核的模块/固件/配置,然后重启。

## 自动化恢复(以 DEPLOY 中记录的 `$root` 为准)

```bash
rel=7.4.0-rc7-tb522fu-loom10
root=/var/lib/tb522fu/vi-stock-backup-<timestamp>
# 1) 恢复模块与固件
cp -a "$root/before/usr/lib/modules/$rel/kernel/sound/soc/qcom/qdsp6/snd-q6apm.ko" \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/qdsp6/snd-q6apm.ko
cp -a "$root/before/usr/lib/modules/$rel/kernel/sound/soc/qcom/qdsp6/q6apm-dai.ko" \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/qdsp6/q6apm-dai.ko
cp -a "$root/before/usr/lib/modules/$rel/kernel/sound/soc/qcom/snd-soc-sc8280xp.ko" \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/snd-soc-sc8280xp.ko
cp -a "$root/before/usr/lib/modules/$rel/kernel/sound/soc/codecs/snd-soc-aw88461.ko" \
 /usr/lib/modules/$rel/kernel/sound/soc/codecs/snd-soc-aw88461.ko
cp -a "$root/before/usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin" \
 /usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin
cp -a "$root/before/usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin" \
 /usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin
# 2) 去掉新配置/drop-in
rm -f /etc/modprobe.d/80-tb522fu-stock.conf
rm -f /etc/systemd/system/tb522fu-module-index.service.d/90-vi-stock.conf
# 若 DEPLOY 时移除了旧 80-vi-daily/80-vi-once,按备份恢复:
# cp -a "$root/before/module-index.d/"* /etc/systemd/system/tb522fu-module-index.service.d/ 2>/dev/null || true
# 3) 如有之前暂存的 tb522fu_vi.ko, 不需要删除旧路径;它不在模块树内
depmod -a "$rel"
systemctl daemon-reload
# 4) 正常重启,再核对已恢复基线哈希与声音。
reboot
```

重启后检查 `uname -r`、基线模块 SHA、`/usr/lib/firmware/...` 哈希;若需要完全无新模块,确保 `90-vi-stock.conf` 不存在且旧 drop-in 状态与备份一致。若无法启动系统,仍可通过 UEFI/boot 分区回退或进入原登录环境处理;本包没有触碰引导配置。
