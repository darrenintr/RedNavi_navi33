#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# Compile a disposable two-kext AuxKC. Never install this minimal collection.
set -eu
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
die() { echo "$*" >&2; exit 1; }
field() { printf '%s\n' "$1" | plutil -extract "$2" raw -o - -; }
[ "$#" = 1 ] || die "Usage: sh $0 '/Volumes/target system'"
sys=$(cd "$1" && pwd -L)
version="$sys/System/Library/CoreServices/SystemVersion.plist"
[ "$(plutil -extract ProductBuildVersion raw -o - "$version")" = 25G342 ] ||
    die "Expected Tahoe 25G342."
gid=$(field "$(diskutil info -plist "$sys")" APFSVolumeGroupID)
groups=$(diskutil apfs listVolumeGroups -plist)
c=0; data=
while field "$groups" "Containers.$c.ContainerReference" >/dev/null 2>&1; do
    g=0
    while group=$(field "$groups" "Containers.$c.VolumeGroups.$g.APFSVolumeGroupUUID" 2>/dev/null); do
        vols="Containers.$c.VolumeGroups.$g.Volumes"; g=$((g + 1))
        [ "$group" = "$gid" ] || continue
        v=0
        while dev=$(field "$groups" "$vols.$v.DeviceIdentifier" 2>/dev/null); do
            role=$(field "$groups" "$vols.$v.Role"); v=$((v + 1))
            [ "$role" = Data ] || continue
            data=$(field "$(diskutil info -plist "$dev")" MountPoint)
        done
    done
    c=$((c + 1))
done
[ -n "$data" ] || die "Mount the matching Data volume first."
kc="$sys/System/Library/KernelCollections"
ext="$data/Library/Extensions"
for p in "$kc/BootKernelExtensions.kc" "$kc/SystemKernelExtensions.kc" \
    "$ext/RedNaviFB.kext/Contents/Info.plist" "$ext/RedNaviAccel2.kext/Contents/Info.plist"; do
    [ -r "$p" ] || die "Missing input: $p"
done
tmp=$(mktemp -d /tmp/rednavi-aux-check.XXXXXX)
out="$tmp/probe.kc"
trap 'rm -f "$out"; rmdir "$tmp"' EXIT
printf 'AuxKC probe v2\nTesting System: %s\nData: %s\n' "$sys" "$data"
# -R rebases collection paths. System, Data, and scratch are three separate
# locations in Recovery; pass their absolute paths in the host namespace.
kmutil create -R / --build 25G342 -n aux -a x86_64 -V release --no-variant-extension \
    -r "$sys/System/Library/Extensions" \
    --allow-missing-kdk -B "$kc/BootKernelExtensions.kc" -S "$kc/SystemKernelExtensions.kc" \
    -A "$out" -x -p "$ext/RedNaviFB.kext" -p "$ext/RedNaviAccel2.kext"
report=$(kmutil inspect -V release --no-variant-extension -A "$out" --show-kext-uuids)
printf '%s\n' "$report"
for id in org.rednavi.RedNaviFB org.rednavi.RedNaviAccel2; do
    printf '%s\n' "$report" | awk -v id="$id" '$1 == id {found=1} END {exit !found}' ||
        die "Missing kext in scratch collection: $id"
done
echo "PASS: scratch AuxKC only. Target KC and Preboot were not updated."
