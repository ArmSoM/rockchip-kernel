# SPDX-License-Identifier: GPL-2.0-only
# shellcheck shell=dash
# Sourced by builddeb for ArmSoM extboot images only.

# Budget for the *whole* incoming tree, including entries that may replace
# existing files. Never assume dpkg has unlinked the old data at this point.
armsom_tree_budget()
{
	local entries margin=$1
	shift
	# find does not follow the System.map link. Avoid parsing file names.
	entries=$(find "$@" -printf '%y %s\n') || return 1
	printf '%s\n' "$entries" | LC_ALL=C awk -v margin="$margin" '
		$1 !~ /^[dfl]$/ || $2 !~ /^[0-9]+$/ { bad = 1; exit }
		{
			blocks = int(($2 + 4095) / 4096)
			if (blocks < 1) blocks = 1
			# Indirect blocks on ext2, including 1 KiB filesystems.
			total += blocks + int((blocks + 254) / 255)
		}
		END {
			if (bad || !NR) exit 1
			printf "%.0f %.0f\n", total * 4096 + margin * 1048576, NR + 32
		}'
}

armsom_prepare_preinst()
{
	local tree=$1 release=$2 scripts=$3 menus=$4
	local preinst=$1/DEBIAN/preinst budget root_bytes root_inodes
	case "$release" in
		''|*[!a-zA-Z0-9.+_~-]*) echo "Invalid kernel release: $release" >&2; return 1 ;;
	esac

	# Preserve room for dpkg metadata, configuration files and hooks.
	budget=$(armsom_tree_budget 8 "$tree/boot") || return 1
	boot_bytes=${budget% *}
	boot_inodes=${budget#* }
	budget=$(armsom_tree_budget 16 "$tree" -path "$tree/boot" -prune -o \
		-path "$tree/DEBIAN" -prune -o) || return 1
	root_bytes=${budget% *}
	root_inodes=${budget#* }

	# Preinst runs before unpacking. Include all data and checks in the
	# control archive, before the normal hooks and uEnv selector backup.
	{
		head -n 1 "$preinst" || return 1
		printf "armsom_release='%s'\n" "$release"
		# builddeb has already restricted each menu to plain file names.
		printf "armsom_menus='%s'\n" "$menus"
		printf 'boot_bytes=%s boot_inodes=%s\n' "$boot_bytes" "$boot_inodes"
		printf 'root_bytes=%s root_inodes=%s\n' "$root_bytes" "$root_inodes"
		cat "$scripts/armsom-boot-preinst" || return 1
		printf '\n'
		tail -n +2 "$preinst" || return 1
	} > "$preinst.new" || return 1
	chmod 755 "$preinst.new" || return 1
	mv -f "$preinst.new" "$preinst"
}
