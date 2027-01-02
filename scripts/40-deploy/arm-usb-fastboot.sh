#!/usr/bin/env bash
# Update only the Q8B recovery files and arm one Boot000A. Power is controlled separately.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
require_cmd adb
require_cmd shasum
: "${ADB_SERIAL:?Set ADB_SERIAL to the Q8B serial number}"
device=(adb -s "$ADB_SERIAL")
cd "$REPO_ROOT"

paths=(build/usb-fastboot/usb.efi build/usb-fastboot/usb.dtb
       build/usb-fastboot/usb.cpio.gz build/firmware/QcomMacosStart.efi)
for file in "${paths[@]}"; do
    [ -s "$file" ] || die "缺少 $file，请先执行 build-uefi 和 usb-fastboot"
done
python3 - <<'PY'
from pathlib import Path
image = Path("build/firmware/QcomMacosStart.efi").read_bytes()
for name in ("USB_FASTBOOT.FLAG", "FBBOOT.LZ4"):
    if name.encode("utf-16-le") not in image:
        raise SystemExit("Rebuild Q8BStart.efi with USB boot support")
PY

"${device[@]}" shell -T sh -se <<'BOARD'
test "$(tr -d '\000' </proc/device-tree/model)" = "Radxa Dragon Q8B"
test "$(findmnt -n -o SOURCE /)" = /dev/sda2
test "$(blockdev --getsize64 /dev/sda1)" = 268435456
test "$(blockdev --getss /dev/sda1)" = 4096
grep -qx PARTUUID=b8a21cc3-ff53-4af4-adb3-672415b8dbda /sys/class/block/sda1/uevent
test -z "$(losetup -j /dev/sda1)"
if findmnt -S /dev/sda1 >/dev/null; then exit 1; fi
efibootmgr | grep -F 'Boot000A* Q8BStart' | grep -F 'File(\EFI\Q8B\Q8BStart.efi)'
if efibootmgr | grep -q '^BootNext:'; then echo "BootNext in use" >&2; exit 1; fi
BOARD

digest=$("${device[@]}" shell sha256sum /dev/sda1 | awk '{print $1}')
[[ "$digest" =~ ^[a-f0-9]{64}$ ]] || die "ESP 校验失败"
log "ESP SHA256=$digest"
if [ "${1:-}" = --dry-run ]; then
    shasum -a 256 "${paths[@]}"
    exit 0
fi
[ "$#" -eq 0 ] || die "可选参数 --dry-run"
backup="backups/usb-fastboot/$digest.img"
mkdir -p backups/usb-fastboot
if [ ! -f "$backup" ]; then
    umask 077
    partial=$(mktemp "$backup.XXXXXXXX")
    trap 'rm -f "$partial"' EXIT
    "${device[@]}" exec-out cat /dev/sda1 > "$partial"
    [ "$(shasum -a 256 "$partial" | awk '{print $1}')" = "$digest" ] || die "备份校验失败"
    mv "$partial" "$backup"
    trap - EXIT
fi
[ "$(shasum -a 256 "$backup" | awk '{print $1}')" = "$digest" ] || die "备份不匹配"
log "校验通过 $backup"

stage=$("${device[@]}" shell mktemp -d /run/q8b-usb.XXXXXXXX)
[[ "$stage" =~ ^/run/q8b-usb\.[a-zA-Z0-9]+$ ]] || die "无法创建暂存目录"
cleanup() {
    "${device[@]}" shell "rm -f $stage/usb.efi $stage/usb.dtb $stage/usb.cpio.gz $stage/Q8BStart.efi $stage/QcomMacosStart.efi $stage/SHA256SUMS && rmdir $stage" || true
}
trap cleanup EXIT
"${device[@]}" push "${paths[@]}" "$stage/"
"${device[@]}" shell "mv $stage/QcomMacosStart.efi $stage/Q8BStart.efi"
shasum -a 256 "${paths[@]}" | sed 's|  .*/|  |;s|  QcomMacosStart.efi$|  Q8BStart.efi|' | "${device[@]}" shell -T "cat > $stage/SHA256SUMS"
"${device[@]}" shell -T sh -se -- "$stage" "$digest" <<'BOARD'
cd "$1"
sha256sum -c SHA256SUMS
exec 9>/run/q8b-esp.lock
flock -n 9
test -z "$(losetup -j /dev/sda1)"
if findmnt -S /dev/sda1 >/dev/null; then exit 1; fi
if efibootmgr | grep -q '^BootNext:'; then exit 1; fi
test "$(sha256sum /dev/sda1 | cut -d' ' -f1)" = "$2"
loop=
detach() {
    if mountpoint -q esp; then umount esp || return 1; fi
    if [ -n "$loop" ]; then losetup -d "$loop"; fi
    rmdir esp
}
mkdir esp
trap detach EXIT
loop=$(losetup -f --show --sector-size 512 /dev/sda1)
mount -t vfat -o nodev,nosuid,noexec "$loop" esp
dir=esp/EFI/Q8B
test -f "$dir/Q8BStart.efi"
for flag in ENTER_FASTBOOT.FLAG BOOT_XNU.FLAG AUTO_BOOT.FLAG FBBOOT.LZ4; do
    test ! -e "$dir/$flag" || { echo "Outstanding boot flag: $flag" >&2; exit 1; }
done
for name in usb.efi usb.dtb usb.cpio.gz Q8BStart.efi; do
    if cmp -s "$name" "$dir/$name"; then continue; fi
    part=$(mktemp "$dir/usb.XXXXXXXX")
    if ! cp "$name" "$part" || ! cmp "$name" "$part" || ! sync "$part" ||
       ! mv -f "$part" "$dir/$name"; then
        rm -f "$part"
        exit 1
    fi
done
(cd "$dir" && sha256sum -c "$1/SHA256SUMS")
# A retry after efibootmgr failed can reuse the already staged request.
if [ ! -f "$dir/USB_FASTBOOT.FLAG" ]; then printf '1' > "$dir/USB_FASTBOOT.FLAG"; fi
sync
detach
trap - EXIT
efibootmgr -n 000A >/dev/null
efibootmgr | grep -E '^BootNext:|^BootOrder:'
efibootmgr | grep -qx 'BootNext: 000A'
BOARD
log "USB Fastboot 已就绪，下一次冷启动生效"
