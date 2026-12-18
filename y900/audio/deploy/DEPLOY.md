# 部署与回滚(loom10 主机候选;未实机验证)

先决条件:Y900/TB522FU、`uname -r` 必须为 `7.4.0-rc7-tb522fu-loom10`、root、充电且无播放/录音、保留现有 `y900-studio2` 配置备份。**首次上机用 `80-tb522fu-guarded.conf`(保留旧 3/32 bound)验证模块和 SP feedback;确认 dmesg 全部通过后,再换 `80-tb522fu-stock.conf`(`pcm_bound=0`)做原厂响度验收。**

## 1. 在主机/板端准备包

```bash
rel=7.4.0-rc7-tb522fu-loom10
pkg=/var/lib/tb522fu/vi-stock-$(date +%Y%m%d%H%M%S)
install -d -m700 "$pkg"
# 将本包内容复制到 $pkg(保持 root:root 700),然后:
(cd "$pkg" && sha256sum --strict -c SHA256SUMS)
```

## 2. 备份现有文件(不可跳过)

```bash
root=/var/lib/tb522fu/vi-stock-backup-$(date +%Y%m%d%H%M%S)
install -d -m700 "$root/before"
for f in \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/qdsp6/snd-q6apm.ko \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/qdsp6/q6apm-dai.ko \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/snd-soc-sc8280xp.ko \
 /usr/lib/modules/$rel/kernel/sound/soc/codecs/snd-soc-aw88461.ko \
 /usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin \
 /usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin; do
  install -D -m600 "$f" "$root/before${f}"
done
# 备份现有 modprobe 配置与任何 80-vi* drop-in
cp -a /etc/modprobe.d "$root/before/etc-modprobe.d" 2>/dev/null || true
cp -a /etc/systemd/system/tb522fu-module-index.service.d "$root/before/module-index.d" 2>/dev/null || true
printf 'backup=%s\n' "$root" | tee "$root/STAMP"
```

当前基线(供核对):`snd-q6apm fee9c06e...`、`q6apm-dai 7a5e38a1...`、`snd-soc-sc8280xp 0073768c...`、`snd-soc-aw88461 6705a8bf...`、`TB522FU-skt-tplg.bin 73042073...`。若是其它基线,以刚备份的文件为准。

## 3. 安装模块/固件/配置

```bash
install -m644 "$pkg/kernel/snd-q6apm.ko" \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/qdsp6/snd-q6apm.ko
install -m644 "$pkg/kernel/q6apm-dai.ko" \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/qdsp6/q6apm-dai.ko
install -m644 "$pkg/kernel/snd-soc-sc8280xp.ko" \
 /usr/lib/modules/$rel/kernel/sound/soc/qcom/snd-soc-sc8280xp.ko
install -m644 "$pkg/kernel/snd-soc-aw88461.ko" \
 /usr/lib/modules/$rel/kernel/sound/soc/codecs/snd-soc-aw88461.ko
install -m644 "$pkg/firmware/TB522FU-skt-tplg.bin" \
 /usr/lib/firmware/qcom/sm8750/TB522FU-skt-tplg.bin
install -m644 "$pkg/firmware/aw88461_acf.bin" \
 /usr/lib/firmware/qcom/sm8750/lenovo/tb522fu/aw88461_acf.bin
install -m644 "$pkg/modprobe.d/80-tb522fu-guarded.conf" /etc/modprobe.d/80-tb522fu-stock.conf
# 首次验证后若要 stock: install -m644 "$pkg/modprobe.d/80-tb522fu-stock.conf" /etc/modprobe.d/80-tb522fu-stock.conf
depmod -a "$rel"
```

停用/备份旧的预冷插 drop-in(若存在 `80-vi-daily.conf`/`80-vi-once.conf`),避免两份 overlay/绑定冲突。

## 4. 预冷插 `tb522fu_vi.ko`

`tb522fu_vi.ko` 必须在 sound platform 设备绑定前 `insmod`,否则 `vi-feedback-dai-link` 不会出现。复用现有 `tb522fu-module-index.service` 的 ExecStartPost(旧包机制):

```bash
# 先确认这是当前 loom10 的预冷插服务,并检查其现有 drop-in:
systemctl cat tb522fu-module-index.service
```

新增一个**晚于既有 60-* drop-in** 的 drop-in(名称避免与旧 `80-vi-*` 冲突;若旧 `80-vi-*` 仍存在先按备份移除):

```ini
# /etc/systemd/system/tb522fu-module-index.service.d/90-vi-stock.conf
[Service]
ExecStartPost=-/sbin/insmod /var/lib/tb522fu/vi-stock-<id>/kernel/tb522fu_vi.ko
```

执行 `systemctl daemon-reload` 后重启。`vi` 模块依赖 `insmod` 路径存在;`package/kernel/tb522fu_vi.ko` 先复制到 `$pkg/kernel/`。重启前确认:
- `/etc/modprobe.d/80-tb522fu-stock.conf` 只保留一个配置(先 guarded 后 stock);
- 没有旧 `vi-once` 进程或旧 `TB522FU-skt-tplg.bin` bind mount;
- 当前无播放/录音。

## 5. 启动后的验收(必须先通过再标通过)

```bash
bash "$pkg/scripts/board-verify.sh" "$pkg"
```

额外逐项确认:
- `/proc/device-tree/sound/vi-feedback-dai-link` 存在,`/proc/asound/cards` 为 `TB522FU`;
- `journalctl -k -b`/`dmesg`: `SKTune graph=40 iid=0x6103 bytes=11120 rc=0`、`AW pair configured ... rc=0`、`MBDRC graph=40 ... enabled=0`、无 `speaker preflight failed`/`Awinic` monitor error;
- `modinfo -F parm q6apm_dai` 有 `pcm_bound`; `/sys/module/q6apm_dai/parameters/pcm_bound` 首次为 `Y`,之后按目标改 `N`;
- 低电平 996/1556 Hz 测试:六颗功放正常、无 fault、无持续 `aw_feedback` 中断;观察 2 分钟温度/电流;
- 再测试 `amixer` 767/1023 边界与用户听感。**不要一开始满幅长时间播放。**

## 6. 回滚

执行 `ROLLBACK.md`。回滚需要恢复模块/拓扑/ACF/options/drop-in 并重启;不要热拔或只替换一个模块。
