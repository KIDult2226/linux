#!/usr/bin/bash
# Install a per-kernel NPU activation bundle and activate.<tag> dispatcher.
# Run as root on the tablet; invoked during every kernel update.
set -euo pipefail
umask 077
export PATH=/usr/bin:/bin:/usr/sbin:/sbin LC_ALL=C

usage() {
	echo "usage: install-npu-bundle.sh --release RELEASE --dir SOURCE [--prefix DIR]" >&2
	exit 2
}

release=
src=
prefix=/usr/local/libexec/y900-npu
while (($#)); do
	case $1 in
	--release) release=${2-}; shift 2 ;;
	--dir) src=${2-}; shift 2 ;;
	--prefix) prefix=${2-}; shift 2 ;;
	-h|--help) usage ;;
	*) echo "unknown argument: $1" >&2; usage ;;
	esac
done

[[ $EUID == 0 ]] || { echo "run as root" >&2; exit 1; }
[[ -n $release && -n $src && -d $src ]] || usage
[[ $release =~ ^[^[:space:]]+-tb522fu-[a-z0-9._-]+$ ]] || { echo "bad release: $release" >&2; exit 2; }
tag=${release##*-tb522fu-}
[[ -n $tag ]] || { echo "bad kernel tag" >&2; exit 2; }
src=$(cd "$src" && pwd)

for f in tb522fu-cdsp-enable.ko tb522fu-cdsp-enable.note cdsp-session.sh fw.sha256 activate.template activate; do
	[[ -f $src/$f ]] || { echo "missing NPU bundle input: $src/$f" >&2; exit 1; }
done

bundle=/var/lib/tb522fu/npu-$tag
tmp=/var/lib/tb522fu/.npu-$tag.new.$$
actfile=/var/lib/tb522fu/.activate-$tag.new.$$
rm -rf "$tmp" "$actfile"
mkdir -m700 "$tmp"
trap 'rm -rf "$tmp" "$actfile"' EXIT

install -m600 "$src/tb522fu-cdsp-enable.ko" "$tmp/tb522fu-cdsp-enable.ko"
install -m600 "$src/tb522fu-cdsp-enable.note" "$tmp/tb522fu-cdsp-enable.note"
install -m600 "$src/cdsp-session.sh" "$tmp/cdsp-session.sh"
install -m600 "$src/fw.sha256" "$tmp/fw.sha256"
printf '%s\n' "$release" > "$tmp/kernel-release"
chmod 600 "$tmp/kernel-release"
( cd "$tmp" && sha256sum tb522fu-cdsp-enable.ko tb522fu-cdsp-enable.note cdsp-session.sh kernel-release > modules.sha256 && chmod 600 modules.sha256 )
modsha=$(sha256sum "$tmp/tb522fu-cdsp-enable.ko" | cut -d' ' -f1)
[[ $modsha =~ ^[0-9a-f]{64}$ ]]

sed -e "s|@EXPECT_KERNEL@|$release|g" \
    -e "s|@BUNDLE@|$bundle|g" \
    -e "s|@MODULE_PIN@|$modsha|g" \
    "$src/activate.template" > "$actfile"
if grep -qE '@(EXPECT_KERNEL|BUNDLE|MODULE_PIN)@' "$actfile"; then
	echo "unreplaced placeholder in activate template" >&2; exit 1
fi
chmod 600 "$actfile"
bash -n "$actfile" "$src/activate" "$tmp/cdsp-session.sh"

chown -R root:root "$tmp" "$actfile"
if [[ -e $bundle ]]; then
	rm -rf "$bundle.prev"
	mv "$bundle" "$bundle.prev"
fi
mv "$tmp" "$bundle"
chown -R root:root "$bundle"
chmod 700 "$bundle"

[[ -d $prefix ]] || { echo "missing prefix: $prefix" >&2; exit 1; }
install -m700 "$actfile" "$prefix/activate.$tag"
install -m755 "$src/activate" "$prefix/activate"
rm -f "$actfile"

manifest=/usr/local/lib/y900-npu/INSTALLED.sha256
if [[ -f $manifest ]]; then
	mantmp=$(mktemp /usr/local/lib/y900-npu/.INSTALLED.sha256.XXXXXX)
	grep -vE "  /usr/local/libexec/y900-npu/(activate|activate\\.$tag)$" "$manifest" > "$mantmp" || true
	printf '%s  %s\n' "$(sha256sum "$prefix/activate" | cut -d' ' -f1)" "$prefix/activate" >> "$mantmp"
	printf '%s  %s\n' "$(sha256sum "$prefix/activate.$tag" | cut -d' ' -f1)" "$prefix/activate.$tag" >> "$mantmp"
	chmod 644 "$mantmp"
	chown root:root "$mantmp"
	mv "$mantmp" "$manifest"
fi
trap - EXIT

echo "installed NPU bundle $bundle for $release"
echo "module sha256: $modsha"
