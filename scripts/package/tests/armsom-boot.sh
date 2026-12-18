#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run as an ordinary user. No real DEBs, mounts, chroot or root access.
set -eu
scripts=$(cd "$(dirname "$0")/.." && pwd)
. "$scripts/armsom-boot-budget.sh"
tmp=$(mktemp -d)
trap 'rm -rf -- "${tmp:?}"' EXIT
cd "$tmp"

release=6.1.118-rk3588
menus='uEnvarmsom-sige7s.txt uEnvarmsom-w3.txt uEnvArmsom.txt'
mkdir -p stage/{boot,DEBIAN,usr/lib/linux-image-"$release"}
printf '%s\n' '#!/bin/bash -e' 'echo hook' > stage/DEBIAN/preinst
truncate -s 43602432 "stage/boot/Image-$release"
truncate -s 6868962 "stage/usr/lib/linux-image-$release/System.map"
ln -s "/usr/lib/linux-image-$release/System.map" "stage/boot/System.map-$release"
armsom_prepare_preinst stage "$release" "$scripts" "$menus"
preinst=stage/DEBIAN/preinst
bash -n "$preinst"
: "${boot_bytes:?}" "${boot_inodes:?}"
# The package must charge System.map to root, not to the extboot budget.
(( boot_bytes > 43602432 + 8388608 && boot_bytes < 43602432 + 9437184 ))
(( boot_inodes == 35 ))
grep -Fxq "boot_bytes=$boot_bytes boot_inodes=$boot_inodes" "$preinst"
[[ $(bash "$preinst" abort-upgrade) == hook ]]

# Only the synthetic filesystem below is used. Redirect absolute mount
# paths in the test copy, never teach the installed script a test bypass.
mkdir -p boot proc/{self,device-tree} run sys/dev/block/disk/{2,3}
sed -e 's|/boot|./boot|g' -e 's|boot[.]/boot|boot/boot|g' -e 's|/proc/|./proc/|g' \
	-e 's|/run/|./run/|g' -e 's|/sys/|./sys/|g' "$preinst" > preinst
printf '%s\n' '1 0 179:3 / / rw - ext4 /dev/mmcblk0p3 rw' \
	'2 1 179:2 / ./boot rw - ext2 /dev/mmcblk0p2 rw' > proc/self/mountinfo
ln -s disk/2 sys/dev/block/179:2
ln -s disk/3 sys/dev/block/179:3
echo 2 > sys/dev/block/disk/2/partition
echo 3 > sys/dev/block/disk/3/partition
echo PARTNAME=boot > sys/dev/block/disk/2/uevent
echo boot_part=2 > proc/cmdline
printf 'rockchip,rk3588s-armsom-sige7s\0rockchip,rk3588\0' > proc/device-tree/compatible
mock_blocks=$((boot_bytes / 4096))
mock_inodes=$boot_inodes
mock_root_blocks=100000
mock_boot_dev=2
mock_owner="linux-image-$release"
touch boot/boot.cmd

dpkg-query()
{
	printf '%s: %s\n' "$mock_owner" "$2"
}

stat()
{
	if [[ $1 == -Lc ]]; then
		if [[ $3 == ./boot ]]; then echo "$mock_boot_dev"; else echo 1; fi
	elif [[ $5 == ./boot ]]; then
		echo "4096 $mock_blocks $mock_inodes"
	else
		echo "4096 $mock_root_blocks 5000"
	fi
}

pass()
{
	[[ $(. ./preinst upgrade) == hook ]] || { echo "FAIL: $1" >&2; exit 1; }
}

reject()
{
	if ( . ./preinst install ) > out 2> err || [[ -s out ]] || ! grep -Fq "$1" err; then
		echo "Expected rejection before hooks: $1" >&2
		cat out err >&2
		exit 1
	fi
}

pass threshold
mock_owner=linux-image-6.1.0-rk3588:arm64 reject 'belongs to'
mock_blocks=$((mock_blocks - 1)) reject 'needs'
mock_inodes=$((mock_inodes - 1)) reject 'inodes'
mock_root_blocks=1 reject '/ needs'
touch boot/build-host
mock_boot_dev=1 reject 'not mounted'
echo chroot > run/armsom-image-build
mock_boot_dev=1 reject 'not mounted'
sed -i '2s/ rw / ro /' proc/self/mountinfo
reject 'writable'
sed -i '2s/ ro / rw /' proc/self/mountinfo
echo 'boot_part=3' > proc/cmdline
reject 'not boot_part'
echo 'boot_part=2 boot_part=2' > proc/cmdline
reject 'duplicate'
echo 'console=tty1' > proc/cmdline
pass label
for board in rk3528-armsom-sige1 rk3576-armsom-cm5-cm4-nano-b-io; do
	printf 'armsom,%s\0' "$board" > proc/device-tree/compatible
	reject 'No uEnv'
	sed -i "s/^armsom_menus=.*/armsom_menus='uEnv${board#*-}.txt'/" preinst
	pass "$board"
done
sed -i '2d' proc/self/mountinfo
mock_boot_dev=1 mock_owner=linux-image-6.1.0-rk3588 pass offline
echo 'ArmSoM kernel preinst checks passed'
