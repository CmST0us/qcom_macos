#!/bin/sh
# Runs in a private /run directory on the development board via adb shell -T.
set -eu
cd "$1"
sha256sum -c SHA256SUMS
exec 9>/run/q8b-esp.lock
flock -n 9
test -z "$(losetup -j /dev/sda1)"
test -z "$(losetup -j /dev/sda3)"
test -z "$(lsblk -no MOUNTPOINT /dev/sda1 /dev/sda3 | tr -d '[:space:]')"
if efibootmgr | grep -q '^BootNext:'; then exit 1; fi
test "$(sha256sum /dev/sda1 | cut -d' ' -f1)" = "$2"
test "$(dd if=/dev/sda3 bs=4096 skip=4703663 count=81 status=none | sha256sum | cut -d' ' -f1)" = "$3"
loop=
part=
detach() {
    if [ -n "$part" ]; then rm -f "$part"; fi
    if mountpoint -q esp; then umount esp || return 1; fi
    if [ -n "$loop" ]; then losetup -d "$loop"; fi
    rmdir esp
}
mkdir esp
trap detach EXIT
loop=$(losetup -f --show --sector-size 512 /dev/sda1)
mount -t vfat -o ro,nodev,nosuid,noexec "$loop" esp
dir=esp/EFI/Q8B
test -f "$dir/Q8BStart.efi"
for flag in USB_FASTBOOT.FLAG ENTER_FASTBOOT.FLAG AUTO_BOOT.FLAG BOOT_ONCE.FLAG FBBOOT.LZ4; do
    test ! -e "$dir/$flag" || { echo "Outstanding boot flag $flag" >&2; exit 1; }
done
printf '%s  %s\n' "$4" "$dir/kernel.macho.trustcache" "$5" "$dir/kernel.macho.vroot" \
       "$6" esp/EFI/UniXNU/Drivers/DarwinBoot.efi | sha256sum -c -
free=$(df -B1 --output=avail esp | tail -1)
if [ -e "$dir/BOOT_XNU.FLAG" ]; then
    # A previous attempt may have committed both files before BootNext failed.
    (cd "$dir" && sha256sum -c "$1/SHA256SUMS")
else
    test "$free" -ge "$(($(stat -c %s BOOT_XNU.FLAG) + $(stat -c %s Q8BStart.efi) + 65536))"
fi
echo "ESP available $free bytes, trial $(stat -c %s BOOT_XNU.FLAG) bytes"
if [ "$7" = verify ]; then exit 0; fi
test "$7" = arm
mount -o remount,rw,nodev,nosuid,noexec "$loop" esp
for name in Q8BStart.efi BOOT_XNU.FLAG; do
    if cmp -s "$name" "$dir/$name"; then continue; fi
    part=$(mktemp "$dir/oneshot.XXXXXXXX")
    cp "$name" "$part"
    cmp "$name" "$part"
    sync "$part"
    mv -f "$part" "$dir/$name"
    part=
    sync -f "$dir"
done
(cd "$dir" && sha256sum -c "$1/SHA256SUMS")
detach
trap - EXIT
efibootmgr -n 000A >/dev/null
efibootmgr | grep -E '^BootNext:|^BootOrder:'
efibootmgr | grep -qx 'BootNext: 000A'
